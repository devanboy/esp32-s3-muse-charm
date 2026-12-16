#!/usr/bin/env python3
"""pin_relay — Waveshare ESP32-S3 Pin ↔ Hermes 的中繼站（Muse Pin Relay + tunnel 工單 seq 12）。

端點（全部綁 127.0.0.1:8788，經 Tailscale Funnel 的 /pin/v1 與 /healthz 路徑對外）：
  POST /pin/v1/utterances            Bearer <device-token>；X-Request-Id（冪等）、X-Device-Id；
                                     body WAV 或 raw PCM(16k/mono/16bit)，上限 5MB
                                     → {request_id, status: queued|done|error, transcript}
  GET  /pin/v1/requests/<rid>?wait=25 同上 token；long-poll ≤25s
                                     → {status: thinking|done|error, reply_text, pages[],
                                        tts_url, tts_bytes}   ← v1.1.0 新增（done 時）
  GET  /pin/v1/requests/<rid>/tts.mp3 同上 token → audio/mpeg（語音尚未合成好回 404）
  GET  /pin/v1/hook-state?kind=pin|home  公開；只回 {seq}（5s 快取＋每 IP 每分鐘 60 次上限）
  GET  /healthz                      → {ok, version, queue_depth}

TTS（v1.1.0）：回覆文字 → edge-tts → 16kHz mono 24kbps MP3 存 tts/<rid>.mp3。
  聲線 zh-CN-YunxiaNeural（Cute 小男孩＝小狐狸人聲），fallback YunxiNeural。
  ★zh-TW-YunJheNeural 在 edge-tts 7.4.2 整句長文必掛（close 1006），短句卻 OK，故不用。
  Markdown/URL/emoji 先清掉；>250 字只唸前段；背景合成 5s 逾時、失敗不阻塞文字回覆。

內部執行緒：
  stt_worker   — 逐條跑 faster-whisper（GPU 優先、失敗退 CPU），結果寫 [muse-pin/v1] 進 home-muse 箱子
  reply_poller — 以 consumer=pin-relay long-poll 箱子，撿 [muse-pin-reply/v1] 存起來給 long-poll 端點
  cleaner      — 每小時刪 7 天前的音檔

log 不記 token、不記完整逐字稿（只記長度＋前 10 字）。
"""
import io
import json
import os
import re
import queue
import secrets
import sqlite3
import subprocess
import sys
import threading
import time
import uuid
import wave

# ----------------------------------------------------------------------------
# 部署設定：搬到其他機器時改這三個路徑（或设同名環境變數覆寫）。
#   RELAY_DIR   — relay.py 所在目錄（relay.db / audio/ / tts/ / log / token 都在这）
#   MUSE_MCP_DIR — muse-mcp clone 位置（含 .venv 與 cli.py）
#   AGENT_MAILBOX_DIR — agent-mailbox 位置（僅 mailbox_client 用；v1.2.1 主鏈已不走）
# ----------------------------------------------------------------------------
RELAY_DIR = os.environ.get("PIN_RELAY_DIR") or os.path.dirname(os.path.abspath(__file__))
MUSE_MCP_DIR = os.environ.get("MUSE_MCP_DIR") or os.path.join(
    os.path.expanduser("~"), "Documents", "Programs", "muse-mcp")
AGENT_MAILBOX_DIR = os.environ.get("AGENT_MAILBOX_DIR") or os.path.join(
    os.path.dirname(MUSE_MCP_DIR), "agent-mailbox")
if AGENT_MAILBOX_DIR not in sys.path:
    sys.path.insert(0, AGENT_MAILBOX_DIR)

DB_PATH = os.path.join(RELAY_DIR, "relay.db")
AUDIO_DIR = os.path.join(RELAY_DIR, "audio")
TTS_DIR = os.path.join(RELAY_DIR, "tts")
LOG_PATH = os.path.join(RELAY_DIR, "relay.log")
TOKEN_FILE = os.path.join(RELAY_DIR, "device_token.txt")
MB_TOKEN_FILE = os.path.join(AGENT_MAILBOX_DIR, "token_home.txt")

BOX = "home-muse"
CONSUMER = "pin-relay"
PORT = 8788
VERSION = "1.2.1"
MAX_BYTES = 5 * 1024 * 1024
AUDIO_TTL_SEC = 7 * 86400
STT_MODEL = "large-v3"
INLINE_WAIT_SEC = 20          # POST 內最多等 STT 多久（超過回 queued）
HOOK_CACHE_SEC = 5
HOOK_RATE_PER_MIN = 60
TTS_TIMEOUT_SEC = 5           # 合成逾時 → tts_url=null，絕不阻塞文字回覆
TTS_MAX_CHARS = 250           # 超過只唸前段
TTS_VOICES = ["zh-CN-YunxiaNeural", "zh-CN-YunxiNeural"]  # 小狐狸＝小男孩音

# ---- v1.2.0：Muse 直連（muse-mcp，GitHub 44★，Noise WebSocket 純協定無瀏覽器）----
# thread 模式＝STT 完成後直接傳進 muse.ai 的「Muse Pin」子聊天室並等回覆；
# mailbox 模式＝舊路（NAS agent-mailbox），留當退路。切換：PIN_RELAY_MUSE_MODE 環境變數。
# v1.2.1（2026-12-16 定案）：Pin 只走直連，mailbox 路徑程式碼移除；
#   PIN_RELAY_MUSE_MODE=mailbox 設了也無效（log 警示）。agent-mailbox 只剩
#   Hermes ↔ Muse 一路在用，Pin 不再碰它。
MUSE_MODE = "thread"  # v1.2.1：mailbox 路徑移除，Pin 只走直連；PIN_RELAY_MUSE_MODE 不再生效
# MUSE_MCP_DIR 已在檔頭部署設定區定義（環境變數 MUSE_MCP_DIR 可覆寫）
MUSE_PY = os.path.join(MUSE_MCP_DIR, ".venv", "Scripts", "python.exe")
MUSE_CLI = os.path.join(MUSE_MCP_DIR, "cli.py")
MUSE_THREAD = os.environ.get("MUSE_PIN_THREAD_ID", "YOUR_MUSE_THREAD_UUID")  # muse.ai「Muse Pin」side chat UUID
MUSE_SEND_WAIT = 600          # cli send --wait：Poll history 等真回覆的上限（秒）
MUSE_SEND_MAX_RETRIES = 5     # 指數退避 2→5→15→30→30s；超過標 send_failed
MUSE_SEND_BACKOFF = [2, 5, 15, 30, 30]

os.makedirs(AUDIO_DIR, exist_ok=True)
os.makedirs(TTS_DIR, exist_ok=True)

# ---------------------------------------------------------------- logging
_log_lock = threading.Lock()


def log(msg):
    line = time.strftime("%Y-%m-%d %H:%M:%S") + " " + str(msg)
    with _log_lock:
        try:
            with open(LOG_PATH, "a", encoding="utf-8") as f:
                f.write(line + "\n")
        except Exception:
            pass


# ---------------------------------------------------------------- device token
def load_device_token():
    if os.path.exists(TOKEN_FILE):
        with open(TOKEN_FILE, "r", encoding="utf-8") as f:
            t = f.read().strip()
            if t:
                return t
    t = "pin-" + secrets.token_urlsafe(24)
    with open(TOKEN_FILE, "w", encoding="utf-8") as f:
        f.write(t + "\n")
    log("device token generated -> %s" % TOKEN_FILE)
    return t


DEVICE_TOKEN = load_device_token()


def mb_client():
    from mailbox_client import Mailbox
    with open(MB_TOKEN_FILE, "r", encoding="utf-8") as f:
        tok = f.read().strip()
    return Mailbox(tok)


# ---------------------------------------------------------------- db
_db_lock = threading.Lock()


def db():
    c = sqlite3.connect(DB_PATH, timeout=30)
    c.row_factory = sqlite3.Row
    return c


def db_init():
    with _db_lock, db() as c:
        c.execute("""CREATE TABLE IF NOT EXISTS requests(
            request_id TEXT PRIMARY KEY,
            device_id  TEXT,
            audio_path TEXT,
            audio_kind TEXT,
            status     TEXT,
            transcript TEXT,
            error      TEXT,
            stt_device TEXT,
            stt_ms     REAL,
            created_ts REAL,
            updated_ts REAL)""")
        # v1.2.0 thread 模式欄位（舊 DB 補列）
        for col, typ in (("muse_state", "TEXT"), ("muse_baseline", "INTEGER"),
                         ("send_attempts", "INTEGER"), ("delivered_ts", "REAL"),
                         ("rec_end_ts", "REAL")):
            try:
                c.execute("ALTER TABLE requests ADD COLUMN %s %s" % (col, typ))
            except sqlite3.OperationalError:
                pass
        c.execute("""CREATE TABLE IF NOT EXISTS hook_state(
            k TEXT PRIMARY KEY,
            v INTEGER)""")
        c.execute("""CREATE TABLE IF NOT EXISTS replies(
            request_id TEXT PRIMARY KEY,
            reply_text TEXT,
            pages_json TEXT,
            box_seq    INTEGER,
            ts         REAL)""")


def q(sql, args=()):
    with _db_lock, db() as c:
        return c.execute(sql, args).fetchall()


def q1(sql, args=()):
    rows = q(sql, args)
    return rows[0] if rows else None


def execute(sql, args=()):
    with _db_lock, db() as c:
        c.execute(sql, args)


# ---------------------------------------------------------------- STT
_whisper = None
_whisper_device = None
_whisper_load_ts = 0.0
_whisper_lock = threading.Lock()


def _add_cuda_dll_dirs():
    """Windows 坑：ctranslate2 的 CUDA 依賴（cublas64_12.dll 等）在 nvidia/* pip 套件的
    bin 目錄裡，但不會自動上 PATH —— 不加會報 'Library cublas64_12.dll is not found'。
    （2026-12-15 實測：add_dll_directory 對 ctypes 有效但 ctranslate2 不吃，
    還要一併注入 PATH 才行；解法＝pip install nvidia-cublas-cu12 ＋ PATH）"""
    import glob
    dirs = []
    for p in sys.path:
        if p.endswith("site-packages") and os.path.isdir(p):
            dirs += glob.glob(os.path.join(p, "nvidia", "*", "bin"))
    for d in dirs:
        try:
            os.add_dll_directory(d)
        except Exception:
            pass
    if dirs:
        os.environ["PATH"] = ";".join(dirs) + ";" + os.environ.get("PATH", "")


def get_whisper():
    global _whisper, _whisper_device, _whisper_load_ts
    with _whisper_lock:
        if _whisper is not None:
            return _whisper
        _add_cuda_dll_dirs()
        from faster_whisper import WhisperModel
        t0 = time.time()
        try:
            _whisper = WhisperModel(STT_MODEL, device="cuda", compute_type="int8_float16")
            _whisper_device = "cuda"
        except Exception as e:
            log("STT cuda init failed (%s), fallback cpu/int8" % e)
            _whisper = WhisperModel(STT_MODEL, device="cpu", compute_type="int8")
            _whisper_device = "cpu"
        _whisper_load_ts = time.time() - t0
        log("STT model loaded device=%s load=%.1fs" % (_whisper_device, _whisper_load_ts))
        return _whisper


def pcm_to_wav_bytes(raw):
    buf = io.BytesIO()
    with wave.open(buf, "wb") as w:
        w.setnchannels(1)
        w.setsampwidth(2)
        w.setframerate(16000)
        w.writeframes(raw)
    return buf.getvalue()


_opencc = None


def _to_hant(text):
    """whisper language=zh 默认吐简体；工單要求繁體中文輸出 → OpenCC s2tw 轉繁。"""
    global _opencc
    if _opencc is None:
        try:
            import opencc
            _opencc = opencc.OpenCC("s2tw")
        except Exception:
            _opencc = False
    if _opencc:
        try:
            return _opencc.convert(text)
        except Exception:
            return text
    return text


# v1.2.1 STT 專有名詞：initial prompt 引導 Whisper（可用 PIN_STT_PROMPT 環境變數自訂），
# 後處理只在上下文合理時替換，不無條件全域改。
STT_INITIAL_PROMPT = os.environ.get(
    "PIN_STT_PROMPT",
    "Muse、Muse Pin、Waveshare、ESP32-S3、Hermes、Tailscale。"
)

# (pattern, replacement, context_needed)；context=None＝任意位置都換，
# 有值＝只在那個詞附近才換（避免改壞正常句子，如「一片」「新聞」）。
_STT_FIXES = [
    ("WeShare", "Waveshare", None),
    ("we share", "Waveshare", None),
    ("News", "Muse", ("那一端", "Hello", "hello", "端", "說", "回")),
    ("片", "Pin", ("muse", "MUSE", "Muse", "Pin", "裝置", "機", "穿戴")),
]


def _post_stt(text):
    t = text or ""
    for pat, rep, ctx in _STT_FIXES:
        if ctx is None:
            t = t.replace(pat, rep)
        else:
            # 只在 ctx 詞出現 ±12 字元範圍內才替換（簡單視窗法）
            out, i = [], 0
            while i < len(t):
                j = t.find(pat, i)
                if j < 0:
                    out.append(t[i:]); break
                window = t[max(0, j - 12): j + len(pat) + 12]
                out.append(t[i:j])
                out.append(rep if any(c in window for c in ctx) else pat)
                i = j + len(pat)
            t = "".join(out)
    return t


def transcribe(path, kind):
    """回 (transcript, device, ms)。kind: wav|pcm"""
    model = get_whisper()
    if kind == "pcm":
        with open(path, "rb") as f:
            raw = f.read()
        src = io.BytesIO(pcm_to_wav_bytes(raw))
    else:
        src = path
    t0 = time.time()
    segments, info = model.transcribe(src, language="zh", beam_size=5, vad_filter=True,
                                      initial_prompt=STT_INITIAL_PROMPT)
    text = _post_stt(_to_hant("".join(s.text for s in segments).strip()))
    return text, _whisper_device, (time.time() - t0) * 1000.0


# ---------------------------------------------------------------- tts
import re as _re

_MD_LINK = _re.compile(r"\[([^\]]*)\]\([^)]*\)")
_URL = _re.compile(r"https?://\S+")
_EMPHOJI = _re.compile(
    "[\U0001F300-\U0001FAFF\U00002600-\U000027BF\U0001F000-\U0001F02F"
    "\U0001F900-\U0001F9FF\U00002190-\U000021FF\U00002B00-\U00002BFF"
    "\U0001F1E6-\U0001F1FF\U0000FE00-\U0000FE0F\U0000200D]+")


def clean_for_tts(text):
    """Markdown 符號/URL/emoji 清掉，只留可念的字。"""
    t = text or ""
    t = _MD_LINK.sub(r"\1", t)          # [文字](url) → 文字
    t = _URL.sub(" ", t)                # 裸 url 去掉
    t = _EMPHOJI.sub(" ", t)            # emoji
    t = t.replace("`", " ").replace("*", " ").replace("#", " ")
    t = t.replace("|", " ").replace("~", " ").replace("^", " ")
    t = _re.sub(r"\s+", " ", t).strip()
    return t[:TTS_MAX_CHARS] if len(t) > TTS_MAX_CHARS else t


def _mp3_duration(path):
    try:
        r = subprocess.run(
            ["ffprobe", "-v", "error", "-show_entries", "format=duration",
             "-of", "csv=p=0", path],
            capture_output=True, text=True, timeout=10)
        return float(r.stdout.strip())
    except Exception:
        return 0.0


def tts_synth(rid, reply_text):
    """回覆文字 → tts/<rid>.mp3（16kHz mono 24kbps）。
    回 True/False；async 呼叫端套 5 秒逾時，失敗不阻塞文字回覆。"""
    text = clean_for_tts(reply_text)
    if not text:
        return False
    out = os.path.join(TTS_DIR, rid + ".mp3")
    raw = out + ".raw"
    try:
        import asyncio
        import edge_tts

        async def _run():
            last = None
            for voice in TTS_VOICES:
                for _attempt in range(2):
                    try:
                        c = edge_tts.Communicate(text, voice)
                        chunks = []
                        async for ch in c.stream():
                            if ch["type"] == "audio":
                                chunks.append(ch["data"])
                        if chunks:
                            return b"".join(chunks)
                    except Exception as e:
                        last = e
                # voice 掛光 → 換下一支
            return None

        loop = asyncio.new_event_loop()
        try:
            buf = loop.run_until_complete(asyncio.wait_for(_run(), timeout=TTS_TIMEOUT_SEC))
        finally:
            loop.close()
        if not buf:
            log("tts no-audio rid=%s text=%r" % (rid, text[:20]))
            return False
        with open(raw, "wb") as f:
            f.write(buf)
        r = subprocess.run(
            ["ffmpeg", "-y", "-loglevel", "error", "-i", raw,
             "-ac", "1", "-ar", "16000", "-b:a", "24k", out],
            capture_output=True, text=True, timeout=30)
        if r.returncode != 0 or not os.path.exists(out):
            log("tts ffmpeg fail rid=%s: %s" % (rid, r.stderr[:120]))
            return False
        log("tts ok rid=%s bytes=%d dur=%.1fs" % (rid, os.path.getsize(out), _mp3_duration(out)))
        return True
    except Exception as e:
        log("tts error rid=%s: %s" % (rid, e))
        return False
    finally:
        try:
            if os.path.exists(raw):
                os.remove(raw)
        except Exception:
            pass


def tts_synth_async(rid, reply_text):
    """背景合成，不阻塞 HTTP/long-poll。"""
    threading.Thread(target=tts_synth, args=(rid, reply_text), daemon=True).start()


# ---------------------------------------------------------------- box writers（v1.2.1 已停用：Pin 只走直連）
# write_pin_message / parse_reply 留著給未來除錯用，主鏈不再呼叫。
def write_pin_message(rid, device_id, transcript):
    ts = time.strftime("%Y-%m-%dT%H:%M:%S+08:00")
    body = "[muse-pin/v1]\nrequest_id=%s\ndevice=%s\nts=%s\n---\n%s" % (rid, device_id, ts, transcript)
    mb = mb_client()
    r = mb.send(BOX, body, frm="home")
    return r


def parse_reply(text):
    """[muse-pin-reply/v1] 信封 → (request_id, 本文)；不是回信封回 None。

    ⚠ 必須 startswith，不能用 in：seq 12 工單本文裡就提到這個 tag 字樣，
    用 in 會把工單自己誤認成一則回覆（2026-12-15 實測踩到）。
    """
    t = (text or "").lstrip()
    if not t.startswith("[muse-pin-reply/v1]"):
        return None
    head, _, body = text.partition("\n---\n")
    m = re.search(r"request_id=(\S+)", head)
    if not m:
        return None
    return m.group(1), body.strip()


# ---------------------------------------------------------------- muse direct（v1.2.0）
def _muse_cli(args, timeout=None):
    """跑 muse-mcp cli.py（自帶 venv），回解析後的 JSON；exit code 非 0 擲錯。"""
    r = subprocess.run([MUSE_PY, MUSE_CLI] + args, cwd=MUSE_MCP_DIR,
                       capture_output=True, text=True, encoding="utf-8", errors="replace",
                       timeout=timeout or (MUSE_SEND_WAIT + 120))
    if r.returncode != 0:
        raise RuntimeError("muse-cli exit %d: %s"
                           % (r.returncode, (r.stderr or r.stdout or "").strip()[:200]))
    return json.loads(r.stdout)


def bump_hook(kind):
    """thread 模式沒有 mailbox seq，hook-state 改用自有計數器（pin＝已送出、home＝已回覆）。"""
    with BOX_STATE.lock:
        if kind == "pin":
            BOX_STATE.last_pin_seq += 1
        else:
            BOX_STATE.last_home_seq += 1
        seq = BOX_STATE.last_pin_seq if kind == "pin" else BOX_STATE.last_home_seq
    try:
        execute("INSERT INTO hook_state(k, v) VALUES(?, ?),"
                " ON CONFLICT(k) DO UPDATE SET v=excluded.v", (kind, seq))
    except Exception:
        pass


def muse_send_and_wait(rid, transcript):
    """傳一則進 muse.ai「Muse Pin」thread 並等真回覆；回回覆文字或 None（逾時）。
    cli 內部以 history baseline 過濾：只有 send 之後、非自我引用的 assistant 事件算回覆。"""
    t0 = time.time()
    res = _muse_cli(["send", transcript, "--thread", MUSE_THREAD,
                     "--wait", str(MUSE_SEND_WAIT)])
    rep = res.get("reply") or {}
    text = (rep.get("text") or "").strip()
    log("muse send rid=%s took=%.0fs reply_len=%d" % (rid, time.time() - t0, len(text)))
    return text or None


def muse_worker():
    """thread 模式主鏈：STT done → 傳 Muse Pin thread → 等回覆 → 存 replies → TTS。
    嚴格一次一則（等完这則才送下則），所以回覆與 request 天然 1:1，不需要信封 id。
    v1.2.1：send 失败改指數退避重試（2→5→15→30→30s，上限 5 次），超過標 send_failed；
    送達聊天室立刻標 delivered_ts（不等回覆），Pin 端可見。"""
    log("muse_worker started (mode=thread thread=%s wait=%ds retries=%d)"
        % (MUSE_THREAD[:8], MUSE_SEND_WAIT, MUSE_SEND_MAX_RETRIES))
    while True:
        row = q1("SELECT * FROM requests WHERE status='done'"
                 " AND transcript IS NOT NULL AND transcript <> ''"
                 " AND (muse_state IS NULL OR muse_state='')"
                 " ORDER BY created_ts LIMIT 1")
        if not row:
            time.sleep(2)
            continue
        rid = row["request_id"]
        attempts = int(row["send_attempts"] or 0)
        execute("UPDATE requests SET muse_state='sent', send_attempts=?, updated_ts=?"
                " WHERE request_id=?", (attempts + 1, time.time(), rid))
        bump_hook("pin")
        # 延遲量測（收尾清單 §4）：只記 request_id、長度與耗時
        rec_end = row["rec_end_ts"] or row["created_ts"]
        t_recv = row["created_ts"]
        t0 = time.time()
        log("timing rid=%s len=%d rec_end_to_recv=%.1fs stt_ms=%.0f send_to_chat=%.1fs"
            % (rid, len(row["transcript"]), t_recv - rec_end,
               (row["stt_ms"] or 0) / 1000.0, t0 - t_recv))
        try:
            text = muse_send_and_wait(rid, row["transcript"])
        except Exception as e:
            nxt = attempts + 1
            if nxt <= MUSE_SEND_MAX_RETRIES:
                wait_s = MUSE_SEND_BACKOFF[min(nxt - 1, len(MUSE_SEND_BACKOFF) - 1)]
                execute("UPDATE requests SET muse_state='', send_attempts=?, error=?, updated_ts=?"
                        " WHERE request_id=?", (nxt, "retry_in_%ds: %s" % (wait_s, str(e)[:120]),
                                                time.time(), rid))
                log("muse send FAILED rid=%s attempt=%d → retry in %ds: %s"
                    % (rid, nxt, wait_s, str(e)[:120]))
                time.sleep(wait_s)
                continue
            execute("UPDATE requests SET muse_state='send_failed', error=?, updated_ts=?"
                    " WHERE request_id=?", (str(e)[:300], time.time(), rid))
            log("muse send FAILED rid=%s after %d attempts: %s" % (rid, nxt, e))
            continue
        if text:
            execute("INSERT OR REPLACE INTO replies VALUES(?,?,?,?,?)",
                    (rid, text, "[]", None, time.time()))
            execute("UPDATE requests SET muse_state='replied', delivered_ts=?, updated_ts=?"
                    " WHERE request_id=?", (time.time(), time.time(), rid))
            log("muse reply stored rid=%s len=%d" % (rid, len(text)))
            bump_hook("home")
            tts_synth_async(rid, text)
        else:
            execute("UPDATE requests SET muse_state='timeout', error='muse_no_reply',"
                    " delivered_ts=?, updated_ts=? WHERE request_id=?",
                    (time.time(), time.time(), rid))
            log("muse no reply within %ds rid=%s（訊息仍留在 thread 裡）" % (MUSE_SEND_WAIT, rid))


# ---------------------------------------------------------------- threads
def stt_worker():
    log("stt_worker started")
    while True:
        row = q1("SELECT * FROM requests WHERE status='queued' ORDER BY created_ts LIMIT 1")
        if not row:
            time.sleep(1)
            continue
        rid = row["request_id"]
        try:
            text, dev, ms = transcribe(row["audio_path"], row["audio_kind"])
            # transcript 空 → 明確錯誤讓 Pin 立刻提示重說，不要寫空信讓 Muse 空等
            # （2026-12-15：seq 41/44/46 三則空逐字稿，Muse 回了空回覆白燒 token）
            if not text.strip():
                execute("UPDATE requests SET status='error', error='empty_transcript',"
                        " stt_device=?, stt_ms=?, updated_ts=? WHERE request_id=?",
                        (dev, ms, time.time(), rid))
                log("stt empty rid=%s device=%s ms=%.0f → status=error(empty_transcript)，不寫 mailbox"
                    % (rid, dev, ms))
            else:
                execute("UPDATE requests SET status='done', transcript=?, error=NULL,"
                        " stt_device=?, stt_ms=?, updated_ts=? WHERE request_id=?",
                        (text, dev, ms, time.time(), rid))
                log("stt done rid=%s device=%s ms=%.0f len=%d head=%r" % (rid, dev, ms, len(text), text[:10]))
                # 同逐字稿 60s 內重播警示（收尾清單 §2 額外保險）：不同 request_id
                # 但內容相同 → 只 log 不擋（使用者可能真的連說兩次）。
                recent = q("SELECT request_id FROM requests WHERE request_id<>? AND transcript=? "
                           " AND updated_ts>? ORDER BY updated_ts DESC LIMIT 1",
                           (rid, text, time.time() - 60))
                if recent:
                    log("duplicate-transcript hint rid=%s matches=%s（60s 內同句，僅警示）"
                        % (rid, recent[0]["request_id"][:8]))
                # v1.2.1：直連是唯一路徑，mailbox 分支移除
                log("muse queue rid=%s（muse_worker 接手直傳 thread）" % rid)
        except Exception as e:
            execute("UPDATE requests SET status='error', error=?, updated_ts=? WHERE request_id=?",
                    (str(e)[:300], time.time(), rid))
            log("stt error rid=%s: %s" % (rid, e))


class BoxState:
    """reply_poller 維護的 hook-state 快取（consumer cursor 看得到箱子全部訊息）。
    seq 持久化到 SQLite：重啟 relay 後 hook-state 不會歸零，pin 韌體不會看到
    seq 16 → 0 的倒退（2026-12-15 實測踩到）。"""

    def __init__(self):
        self.last_pin_seq = 0
        self.last_home_seq = 0
        self.lock = threading.Lock()
        try:
            for k, attr in (("pin", "last_pin_seq"), ("home", "last_home_seq")):
                row = q1("SELECT v FROM hook_state WHERE k=?", (k,))
                if row:
                    setattr(self, attr, int(row["v"]))
        except Exception:
            pass

    def note(self, msg):
        text = (msg.get("text") or "")
        frm = msg.get("from")
        seq = msg.get("seq")
        is_pin = text.startswith("[muse-pin/v1]") or text.startswith("[muse-pin-reply/v1]")
        with self.lock:
            changed = False
            if text.startswith("[muse-pin/v1]"):
                new = max(self.last_pin_seq, seq or 0)
                if new != self.last_pin_seq:
                    self.last_pin_seq = new; changed = True
            if frm == "home" and not is_pin:
                new = max(self.last_home_seq, seq or 0)
                if new != self.last_home_seq:
                    self.last_home_seq = new; changed = True
            if changed:
                try:
                    execute("INSERT INTO hook_state(k, v) VALUES('pin', ?),"
                            "('home', ?) ON CONFLICT(k) DO UPDATE SET v=excluded.v",
                            (self.last_pin_seq, self.last_home_seq))
                except Exception:
                    pass


BOX_STATE = BoxState()


def reply_poller():
    """v1.2.1 已停用（Pin 只走直連）：不再 long-poll 信箱撿 [muse-pin-reply/v1]。
    main() 不再起這個執行緒；函式留著供除錯時手動呼叫。"""
    log("reply_poller started (consumer=%s)" % CONSUMER)
    mb = mb_client()
    while True:
        try:
            r = mb.recv(BOX, wait=25, consumer=CONSUMER)
            msgs = r.get("msgs") or []
            for m in msgs:
                BOX_STATE.note(m)
                pr = parse_reply(m.get("text") or "")
                if pr:
                    rid, body = pr
                    execute("INSERT OR REPLACE INTO replies VALUES(?,?,?,?,?)",
                            (rid, body, "[]", m.get("seq"), time.time()))
                    log("reply picked up rid=%s box_seq=%s len=%d" % (rid, m.get("seq"), len(body)))
                    # 背景合成語音（5s 逾時、失敗不阻塞；Pin 端可之後再拉 tts.mp3）
                    tts_synth_async(rid, body)
            nxt = r.get("next")
            if nxt:
                mb.ack(BOX, CONSUMER, nxt)
            if not msgs:
                continue
        except Exception as e:
            log("reply_poller error: %s" % e)
            time.sleep(5)
            try:
                mb = mb_client()
            except Exception:
                pass


def cleaner():
    log("cleaner started (ttl=%dd)" % (AUDIO_TTL_SEC // 86400))
    while True:
        time.sleep(3600)
        cutoff = time.time() - AUDIO_TTL_SEC
        n = 0
        for d in (AUDIO_DIR, TTS_DIR):
            if not os.path.isdir(d):
                continue
            for fn in os.listdir(d):
                p = os.path.join(d, fn)
                try:
                    if os.path.getmtime(p) < cutoff:
                        os.remove(p)
                        n += 1
                except Exception:
                    pass
        if n:
            log("cleaner removed %d old audio files" % n)


# ---------------------------------------------------------------- http
from flask import Flask, request, jsonify, abort  # noqa: E402

app = Flask(__name__)
# 不設 MAX_CONTENT_LENGTH：werkzeug 會在上傳中途就回 413 並關連線，
# 客戶端看到的是 connection reset 而不是 413（2026-12-15 實測）。
# 改为讀完 body 後在 handler 裡手動判 >5MB。
app.config["MAX_CONTENT_LENGTH"] = None


def _authed():
    h = request.headers.get("Authorization", "")
    ok = secrets.compare_digest(h, "Bearer " + DEVICE_TOKEN)
    if not ok:
        log("AUTH-FAIL hdr_len=%d hdr_sha=%s mem_len=%d mem_sha=%s hdr_repr=%r" % (
            len(h),
            __import__("hashlib").sha256(h.encode()).hexdigest()[:12],
            len(DEVICE_TOKEN),
            __import__("hashlib").sha256(DEVICE_TOKEN.encode()).hexdigest()[:12],
            h[:60]))
    return ok


def _json_err(code, msg):
    return jsonify({"error": msg}), code


@app.errorhandler(413)
def too_large(e):
    return _json_err(413, "body > 5MB")


@app.get("/healthz")
def healthz():
    depth = q1("SELECT COUNT(*) AS n FROM requests WHERE status='queued'")["n"]
    return jsonify({"ok": True, "version": VERSION, "queue_depth": depth})


@app.post("/pin/v1/utterances")
def utterances():
    if not _authed():
        return _json_err(401, "bad device token")
    rid = (request.headers.get("X-Request-Id") or "").strip() or str(uuid.uuid4())
    device = (request.headers.get("X-Device-Id") or "").strip() or "muse-pin-01"
    data = request.get_data()
    if len(data) > MAX_BYTES:
        return _json_err(413, "body > 5MB")
    if not data:
        return _json_err(400, "empty body")
    kind = "wav" if data[:4] == b"RIFF" else "pcm"

    row = q1("SELECT * FROM requests WHERE request_id=?", (rid,))
    if row:
        # 冪等：同 request_id 回既有結果；error 的允許重送（重排 STT，且要继续等結果，
        # 不能把舊的 error 列直接回給對方 —— 2026-12-15 實測踩到）
        if row["status"] == "error" and kind == row["audio_kind"]:
            with open(row["audio_path"], "wb") as f:
                f.write(data)
            execute("UPDATE requests SET status='queued', error=NULL, send_attempts=0,"
                    " rec_end_ts=?, updated_ts=? WHERE request_id=?",
                    (time.time(), time.time(), rid))
            log("utterance re-queued (retry) rid=%s" % rid)
        else:
            return jsonify({"request_id": rid, "status": row["status"],
                            "transcript": row["transcript"]}), 200
    else:
        ext = kind
        path = os.path.join(AUDIO_DIR, rid + "." + ext)
        with open(path, "wb") as f:
            f.write(data)
        # rec_end_ts ≈ Relay 收到時刻（Pin 錄完立刻上傳，延遲＝上傳時間）
        now = time.time()
        execute("INSERT INTO requests(request_id, device_id, audio_path, audio_kind, status,"
                " transcript, error, created_ts, updated_ts, rec_end_ts) VALUES(?,?,?,?, 'queued', NULL, NULL, ?, ?, ?)",
                (rid, device, path, kind, now, now, now))
        log("utterance queued rid=%s device=%s kind=%s bytes=%d" % (rid, device, kind, len(data)))

    t0 = time.time()
    while time.time() - t0 < INLINE_WAIT_SEC:
        row = q1("SELECT * FROM requests WHERE request_id=?", (rid,))
        if row["status"] in ("done", "error"):
            return jsonify({"request_id": rid, "status": row["status"],
                            "transcript": row["transcript"], "error": row["error"]}), 200
        time.sleep(0.2)
    return jsonify({"request_id": rid, "status": "queued", "transcript": None}), 200


@app.get("/pin/v1/requests/<rid>")
def get_request(rid):
    if not _authed():
        return _json_err(401, "bad device token")
    wait = min(max(int(request.args.get("wait", 25) or 25), 0), 25)
    deadline = time.time() + wait
    while True:
        row = q1("SELECT * FROM requests WHERE request_id=?", (rid,))
        if not row:
            return _json_err(404, "unknown request_id")
        if row["status"] == "error":
            return jsonify({"status": "error", "error": row["error"],
                            "reply_text": None, "pages": []}), 200
        if row["status"] == "done":
            rep = q1("SELECT * FROM replies WHERE request_id=?", (rid,))
            if rep:
                # 語音欄位：檔案已存在才報 url（合成是背景執行，可能還沒好）
                tts_path = os.path.join(TTS_DIR, rid + ".mp3")
                tts_ok = os.path.exists(tts_path)
                return jsonify({"status": "done", "reply_text": rep["reply_text"],
                                "pages": json.loads(rep["pages_json"] or "[]"),
                                "tts_url": ("/pin/v1/requests/%s/tts.mp3" % rid) if tts_ok else None,
                                "tts_bytes": os.path.getsize(tts_path) if tts_ok else None}), 200
            # thread 模式：Muse 沒回（逾時/失敗）→ 別讓 Pin 无限等
            ms = row["muse_state"]
            if ms in ("timeout", "send_failed"):
                return jsonify({"status": "error",
                                "error": row["error"] or ("muse_%s" % ms),
                                "reply_text": None, "pages": []}), 200
        if time.time() >= deadline:
            return jsonify({"status": "thinking", "reply_text": None, "pages": []}), 200
        time.sleep(0.5)


@app.get("/pin/v1/requests/<rid>/tts.mp3")
def get_tts(rid):
    if not _authed():
        return _json_err(401, "bad device token")
    row = q1("SELECT * FROM requests WHERE request_id=?", (rid,))
    if not row:
        return _json_err(404, "unknown request_id")
    path = os.path.join(TTS_DIR, rid + ".mp3")
    if not os.path.exists(path):
        return _json_err(404, "tts not ready")
    from flask import send_file
    return send_file(path, mimetype="audio/mpeg",
                     download_name=rid + ".mp3", as_attachment=False)


_RATE = {}
_RATE_LOCK = threading.Lock()


@app.get("/pin/v1/hook-state")
def hook_state():
    kind = request.args.get("kind", "")
    if kind not in ("pin", "home"):
        return _json_err(400, "kind must be pin|home")
    ip = request.headers.get("X-Forwarded-For", request.remote_addr or "?").split(",")[0].strip()
    now = time.time()
    with _RATE_LOCK:
        hits = [t for t in _RATE.get(ip, []) if now - t < 60]
        if len(hits) >= HOOK_RATE_PER_MIN:
            return _json_err(429, "rate limit")
        hits.append(now)
        _RATE[ip] = hits
    with BOX_STATE.lock:
        seq = BOX_STATE.last_pin_seq if kind == "pin" else BOX_STATE.last_home_seq
    return jsonify({"seq": seq})


# tailscale serve 轉發時會「吃掉路徑前綴」（實測：公開 /pin/v1/hook-state 抵達 relay 時
# 變成 /hook-state；公開 /healthz 變成 /）。所以剝掉前綴後的形勢也要登記，
# 讓「有前綴」與「無前綴」兩種抵達形式都能路由。Pin 韌體只需打公開 URL，無感。
app.add_url_rule("/", "healthz_root", healthz)
app.add_url_rule("/utterances", "utterances_plain", utterances, methods=["POST"])
app.add_url_rule("/requests/<rid>", "get_request_plain", get_request)
app.add_url_rule("/requests/<rid>/tts.mp3", "get_tts_plain", get_tts)
app.add_url_rule("/hook-state", "hook_state_plain", hook_state)


def main():
    db_init()
    threading.Thread(target=stt_worker, daemon=True).start()
    # v1.2.1：Pin 只走直連。reply_poller（mailbox 撿回覆）不再啟動。
    # MUSE_MODE 已寫死 "thread"（mailbox 環境變數不再生效），直接起 worker。
    threading.Thread(target=muse_worker, daemon=True).start()
    threading.Thread(target=cleaner, daemon=True).start()
    # 预热模型（第一则上传才载会太慢）
    threading.Thread(target=get_whisper, daemon=True).start()
    log("pin_relay v%s starting on 127.0.0.1:%d (token file=%s, muse_mode=%s)"
        % (VERSION, PORT, TOKEN_FILE, MUSE_MODE))
    try:
        app.run(host="127.0.0.1", port=PORT, threaded=True, debug=False,
                use_reloader=False)
    except OSError as e:
        # 已被佔用＝已有實例在跑（排程重覆啟動時 happens）
        log("port %d busy, another instance running: %s" % (PORT, e))
        sys.exit(0)


if __name__ == "__main__":
    main()