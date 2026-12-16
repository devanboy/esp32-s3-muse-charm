# `relay/` — Home PC Relay & TTS Service (Part 2)

Home PC Relay：Pin 語音中繼站。流程：

```
Pin 錄音(WAV) → POST /pin/v1/utterances → Whisper STT（本機 GPU）
  → muse-mcp 直連進「Muse Pin」副聊天室 → 等回覆
  → edge-tts + ffmpeg 合成 16kHz mono 24kbps MP3
  → Pin long-poll 拿回覆與 tts_url → 拉 MP3 播放
```

## 檔案

| 檔案 | 說明 |
|---|---|
| `relay.py` | 主程式（Flask + stt_worker / muse_worker / cleaner） |
| `requirements.txt` | Python 依賴（flask、faster-whisper、opencc、edge-tts、nvidia CUDA） |
| `device_token.example.txt` | token 範本；實際 `device_token.txt` 不進 Git（缺失時自動生成） |
| `run_pin_relay.vbs` | 無視窗常駐啟動器（Windows 排程每 5 分鐘拉起；relay 內建 port 鎖防重覆） |
| `setup_funnel.ps1` | Tailscale Funnel 設定指令範本（含前綴剝除注意事項） |

完整 API 規格、STT/TTS 管線、常駐重啟與除錯清單見
[docs/02-relay-and-tunnel.md](../docs/02-relay-and-tunnel.md)。

## 快速開始

```powershell
python -m venv .venv
.venv\Scripts\pip install -r relay\requirements.txt
# ffmpeg 另裝：winget install Gyan.FFmpeg
copy relay\device_token.example.txt relay\device_token.txt  # 或留空讓它自動生成
cscript //nologo relay\run_pin_relay.vbs
curl http://127.0.0.1:8788/healthz
```

## Security

Never commit `device_token.txt`, `.env`, or personal credentials.
Log 只記 request_id、長度與耗時——不記 token、不記完整逐字稿。