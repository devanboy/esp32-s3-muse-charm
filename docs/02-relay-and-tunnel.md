# ESP32-S3 Muse Charm — Part 2（家機通道轉傳、Whisper STT 與 TTS MP3）

> **負責 Agent**：家機 Hermes Agent
> **狀態**：✅ Done（relay v1.2.1，2026-12-16）

本頁是 Home PC Relay 的完整建置與維護手冊。Relay 是一支常駐 Python（Flask）服務，
綁 `127.0.0.1:8788`，經 Tailscale Funnel 對外，負責：

```
Pin 錄音(WAV 16k/mono/16bit) → POST /pin/v1/utterances
  → Whisper large-v3 STT（本機 GPU，CUDA 優先、退 CPU）＋ OpenCC 轉繁＋專有名詞後處理
  → muse-mcp 直連進 muse.ai「Muse Pin」副聊天室（cli.py send --wait）
  → 回覆存 replies → edge-tts + ffmpeg 合成 16kHz mono 24kbps MP3
  → Pin long-poll /pin/v1/requests/{id} 拿回覆與 tts_url → 拉 MP3 播放
```

原始碼：[`relay/relay.py`](../relay/relay.py)（去機密化版）、[`relay/requirements.txt`](../relay/requirements.txt)。

---

## 1. Tailscale Funnel 設定

Relay 只綁本機 `127.0.0.1:8788`，對外靠 Tailscale Funnel 的 HTTPS 入口
（公網格式：`https://<your-host>.<tailnet>.ts.net`）。

### 1.1 路由

```bash
# 一次性設定（家機 PC 上執行）
tailscale funnel 8788 on            # 全入口轉發到 127.0.0.1:8788
tailscale funnel status             # 確認 HTTPS 入口 URL
```

Pin 韌體打的是 `https://<ts-host>/pin/v1/...` 與 `/healthz`。

### 1.2 前綴剝除（重要，程式碼已兼容）

Tailscale Funnel 轉發時**會吃掉路徑前綴**：公開 `/pin/v1/hook-state` 抵達 relay 時
變成 `/hook-state`；公開 `/healthz` 抵達時變成 `/`。relay.py 因此為每個端點**同時登記
「有前綴」與「無前綴」兩條路由**（`app.add_url_rule("/hook-state", ...)` 等），
兩種抵達形式都能路由。Pin 韌體只需打公開 URL，無感。

維護時注意：新增端點也要补這組雙路由，否則公網打得通、本機 curl 會 404。

---

## 2. API 規格

所有 `/pin/v1/*` 端點都要 `Authorization: Bearer <device-token>`
（token 存 `relay/device_token.txt`，見 §3；`/healthz` 與 hook-state 公開）。

### `GET /healthz`

驗活。回 `{"ok": true, "version": "1.2.1", "queue_depth": <STT 佇列深度>}`。
（無前綴抵達形式為 `GET /`。）

### `POST /pin/v1/utterances`

上傳錄音。Headers：

| Header | 必要 | 說明 |
|---|---|---|
| `Authorization` | ✅ | `Bearer <device-token>` |
| `X-Request-Id` | 建議 | 冪等鍵；缺漏時伺服器生成 uuid4 |
| `X-Device-Id` | 否 | 裝置識別（預設 `muse-pin-01`） |

Body：WAV（`RIFF` 開頭）或 raw PCM（16kHz/mono/16bit），上限 **5MB**（超過回 413）。

冪等语义（核心，收尾清單 §2）：
- **同 `X-Request-Id` 重送** → 直接回既有 `status`/`transcript`，不進 STT、不再打 Muse。
- `status='error'` 的列允許重送重排（重跑 STT，`send_attempts` 歸零）。
- 送達聊天室**立刻**標 `delivered_ts`（不等回覆），Long-poll 端點才不會重複入列。
- 額外保險：同 `transcript` 60 秒內出現（不同 rid）只 log 警示，不擋。

回 `{"request_id", "status": "queued|done|error", "transcript", "error"}`。
POST 內最多同步等 STT **20 秒**（`INLINE_WAIT_SEC`），超過回 `queued`，由 Pin 改走 long-poll。

### `GET /pin/v1/requests/{request_id}?wait=25`

Long-poll 等回覆（`wait` 0–25 秒，上限 25）。回：

```json
{"status": "thinking|done|error", "reply_text": "...", "pages": [],
 "tts_url": "/pin/v1/requests/{id}/tts.mp3", "tts_bytes": 88784}
```

- `done` 且語音合成完成時才給 `tts_url`（合成是背景執行，可能還沒好）。
- Muse 逾時（`timeout`）或重試耗盡（`send_failed`）→ 回 `status=error`，Pin 不再空等。

### `GET /pin/v1/requests/{request_id}/tts.mp3`

語音檔（`audio/mpeg`）。合成中回 404（Pin 端有 3 次重試、每次間隔 1.5s 的容錯）。

### `GET /pin/v1/hook-state?kind=pin|home`

公開、只回 `{"seq": N}`；5 秒快取＋每 IP 每分鐘 60 次上限（超過回 429）。
thread 模式下 seq 是 relay 自有計數器：`pin`＝已送出、`home`＝已回覆，持久化在 SQLite
（重啟不歸零，Pin 韌體不會看到倒退）。

---

## 3. 建置與常駐

### 3.1 檔案

| 檔案 | 用途 |
|---|---|
| `relay/relay.py` | 主程式（Flask + 三條 worker 執行緒） |
| `relay/requirements.txt` | Python 依賴（含 CUDA 套件與 OpenCC） |
| `relay/device_token.example.txt` | token 範本；實際 `device_token.txt` 不進 Git |
| `relay/run_pin_relay.vbs` | 無視窗常駐啟動器（Windows 排程用） |
| `relay/setup_funnel.ps1` | Tailscale Funnel 設定指令範本 |

### 3.2 依賴安裝

```powershell
python -m venv .venv
.venv\Scripts\pip install -r relay\requirements.txt
# ffmpeg / ffprobe 需另行安裝（TTS 管線用）：winget install Gyan.FFmpeg
```

CUDA 坑（relay.py 已處理）：`ctranslate2` 的 CUDA 依賴（`cublas64_12.dll` 等）在
`nvidia/*` pip 套件的 `bin` 目錄，不會自動上 PATH —— relay.py 啟動時會把它們注入
`PATH` 與 `add_dll_directory`，否则报 `Library cublas64_12.dll is not found`。
無 GPU 時自動退 `cpu/int8`，功能不變、只是慢。

### 3.3 Device token

```powershell
copy relay\device_token.example.txt relay\device_token.txt   # 或讓 relay 自動生成
```

首次啟動若無 `device_token.txt` 會自動產生一組 `pin-…` token 寫入。
韌體端把同一token填進 `firmware/secrets.h` 的 `DEVICE_TOKEN_LOCAL_ONLY`。
**token 檔不進 Git**（`.gitignore` 已列）。

### 3.4 常駐與重啟（Windows）

排程每 5 分鐘拉起一次 `run_pin_relay.vbs`（`sh.Run` 無視窗、`False` 不等待）；
relay.py 內建 **port 鎖**：8788 已被佔用時 log `port busy` 後自己退出，所以重覆觸發無害。

手動重啟：

```powershell
# 找到舊行程並殺掉（避免舊行程快取舊 token 造成 401）
netstat -ano | findstr :8788
taskkill /PID <pid> /F
cscript //nologo relay\run_pin_relay.vbs
```

> ⚠️ **401 排查要點**：換過 `device_token.txt` 後**一定要殺舊行程**——舊行程記憶體裡
> 快取的是舊 token，會一直回 401，直到重啟才載入新值。relay 的 AUTH-FAIL log 會印
> 到達端/記憶體端 token 的 sha256 前 12 字元與長度（不印 token 本體），可快速比對。

### 3.5 常駐執行緒（v1.2.1）

| 執行緒 | 職責 |
|---|---|
| `stt_worker` | 逐條跑 faster-whisper（GPU 優先退 CPU）→ OpenCC 轉繁 → 專有名詞後處理；空逐字稿標 `empty_transcript` |
| `muse_worker` | 直連 Muse：`cli.py send --thread <Muse Pin> --wait 600`；失敗指數退避 2→5→15→30→30s、上限 5 次，超過標 `send_failed`；嚴格一次一則（回覆與 request 天然 1:1） |
| `cleaner` | 每小時刪 `audio/`、`tts/` 7 天前檔案 |
| `get_whisper` | 啟動時預熱模型（避免第一則上傳才載入） |

> v1.2.1 起 **Pin 只走直連**：mailbox 路徑（`write_pin_message` / `reply_poller`）已在
> `main()` 移除啟動行，函式留著供除錯。`MUSE_MODE` 寫死 `"thread"`，環境變數不再生效。
> `agent-mailbox` 只剩 Hermes ↔ Muse 一路在用。

---

## 4. STT 管線（Whisper）

- 模型：`faster-whisper` `large-v3`，`language="zh"`、`beam_size=5`、`vad_filter=True`。
- GPU：`cuda` + `int8_float16`；初始化失敗退 `cpu` + `int8`。
- **專有名詞 initial prompt**（可透過環境變數 `PIN_STT_PROMPT` 自訂，只影響第一個 30 秒窗，對短句夠用）：
  預設包含 `Muse、Muse Pin、Waveshare、ESP32-S3、Hermes、Tailscale`，可自行加入常用人名與專有名詞。
- **後處理替換用上下文視窗（±12 字元），不全域替換**：
  - `WeShare/we share→Waveshare`：無條件替換。
  - `News→Muse`：僅在「那一端／Hello／端／說／回」附近（避免改壞「新聞」）。
  - `片→Pin`：僅在「muse/Muse/Pin/裝置/機/穿戴」附近（避免改壞「一片葉子」）。
- Whisper `language=zh` 默认吐簡體 → `OpenCC s2tw` 轉繁（缺套件時跳過，不報錯）。
- 空逐字稿 → `status=error, error=empty_transcript`，**不寫下游**（Pin 立刻提示重說）。

### 延遲實測（2026-12-16，含 VM 喚醒）

| 段落 | 耗時 |
|---|---|
| 錄音結束→Relay 收到 | ~0s（上傳延遲） |
| STT（GPU int8） | ~1.3s |
| 送進聊天室（send_to_chat） | ~2.9s |
| Muse 回覆（含 VM 喚醒） | ~15s（首次）／~7s（VM 已醒） |

---

## 5. TTS 管線（edge-tts + ffmpeg）

- 引擎：`edge-tts` 7.4.2，聲線 `zh-CN-YunxiaNeural`（小狐狸＝小男孩音），
  fallback `zh-CN-YunxiNeural`。
  ⚠️ `zh-TW-YunJheNeural` 在 7.4.2 整句長文必掛（close 1006）但短句 OK → **不用**。
- 前處理：Markdown 連結/URL/emoji/符號清掉；>250 字只唸前段（`TTS_MAX_CHARS`）。
- 轉碼：`ffmpeg -ac 1 -ar 16000 -b:a 24k` → `tts/<rid>.mp3`（16kHz mono 24kbps）。
- **超時容錯**：背景執行緒合成、`asyncio.wait_for` 5 秒逾時；voice 掛光換下一支、
  每支重试 2 次；全部失敗 → `tts_url=null`，**絕不阻塞文字回覆**（Pin 端仍可讀文字）。
- 快取：`tts/<rid>.mp3`；`cleaner` 每小時清 7 天前檔案。

---

## 6. 除錯與自檢清單

```bash
# 1. 驗活（公網）
curl https://<ts-host>/healthz
# → {"ok":true,"version":"1.2.1","queue_depth":0}

# 2. 本機驗活（繞過 Funnel）
curl http://127.0.0.1:8788/healthz

# 3. 401 排查：比對 AUTH-FAIL log 的 sha256 前 12 字元
#    hdr_sha（到達端）vs mem_sha（relay 記憶體）→ 不同＝舊行程快取舊 token → 重啟
grep AUTH-FAIL relay.log | tail -3

# 4. STT 是否正常（看最近一則的 stt done 行，含 device/ms/len）
grep "stt done" relay.log | tail -3

# 5. TTS 是否合成成功（tts ok 行含 bytes/dur；tts error/ffmpeg fail 為失敗）
grep "tts " relay.log | tail -5

# 6. Muse 直連是否健康（muse send rid=… took=… reply_len=…）
grep "muse send" relay.log | tail -3

# 7. 重試退避是否在跑（retry_in_Ns / send_failed）
grep -E "retry_in|send_failed" relay.log | tail -5

# 8. 延遲四段量測（只記 rid、長度、耗時，無 token 無全文）
grep "timing rid=" relay.log | tail -3

# 9. 舊通道是否關乾淨（v1.2.1 後新日期應零筆）
grep -c "reply_poller\|box write" relay.log
```

### 已知坑（實測）

| 坑 | 解法 |
|---|---|
| `cublas64_12.dll is not found` | pip `nvidia-cublas-cu12` + PATH 注入（relay.py 已做） |
| Muse VM 睡著 → WS upgrade 502 | muse-mcp `cli.py` 自動 wake（3 次×8s）；wake 後約 20s 可用 |
| `zh-TW-YunJheNeural` 長文掛 | 改用 `zh-CN-YunxiaNeural` |
| Tailscale 吃路徑前綴 | 雙路由登記（`add_url_rule` 無前綴版） |
| 換 token 後一直 401 | 舊行程快取舊 token → taskkill 重啟 |
| 舊逐字稿重播 | `request_id` 持久化去重 + `muse_state` 已標記的不重撿 |
| Muse 回覆串流只拿到第一句 | `cli.py send --wait` 有穩定化迴圈（文字 5s 不變才回，上限 45s） |

---

## 7. 安全邊界

- **不進 Git**：`device_token.txt`、`.env`、Wi-Fi 密碼、API key、`audio/`、`tts/`、`relay.db`、`relay.log`。
- log 只記 `request_id`、長度與耗時——**不記 token、不記完整逐字稿/回覆**。
- 後果性動作（寄信、購物、刪除）仍由使用者在 App 確認，Pin 語音不直接執行。
- 本專案為公開開源範本：所有個人 hostname、Wi-Fi SSID、Muse.ai Thread UUID 與 Token 均透過本機 `firmware/secrets.h` 或環境變數注入，嚴禁寫死在程式碼中。