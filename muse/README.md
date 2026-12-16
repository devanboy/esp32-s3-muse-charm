# muse/ 設定範本（Part 3）

本目錄是 Muse.ai 端的去機密化範本，配合 `docs/03-muse-ai-integration.md` 使用。所有真實 Token、API Key、聊天室 ID、主機名都不要寫進這裡；實際值只放本機 secrets 設定。

## 檔案一覽

| 檔案 | 用途 | 現行狀態 |
|---|---|---|
| `config.example.env` | 環境變數範本（全為 placeholder） | 複製到本機後填值，不進 git |
| `prompts/pin-system-prompt.md` | Pin 專用 System Prompt／人格與回覆規範 | 設定給 Pin 專用副聊天室 |
| `prompts/hook-worker-prompt-legacy.md` | 舊版 mailbox worker 指令範本 | 歷史參考，直連環境不用 |
| `hooks/muse-home-watch.sh.example` | Hermes mailbox 序號監聽 hook | **啟用**，每 5 秒偵測 |
| `hooks/muse-pin-watch.sh.example` | Pin mailbox 序號監聽 hook | **停用**，Pin 已改直連 |

## 設定步驟

1. 複製 `config.example.env` 到本機設定位置，填入自己的 Relay 位址與憑證；確認該檔在 `.gitignore` 內。
2. 在 Muse.ai 開 Pin 專用副聊天室，貼開室說明，並把 `prompts/pin-system-prompt.md` 設為該聊天室的人格／回覆規範。
3. 設定 Relay 直連橋接（muse-mcp `cli.py send --wait`）：逐字稿進副聊天室、回覆回 Relay 顯示到 Pin 並合成 TTS。
4. 若使用 Hermes mailbox 通道，依平台 hook 機制安裝 `muse-home-watch`，輪詢間隔 5 秒，投遞到 Hermes 專用副聊天室。
5. `muse-pin-watch` 保持停用。只有在沒有直連、必須走 mailbox 的復現環境才啟用，且啟用時停用直連，避免雙送。
6. 依 `docs/03-muse-ai-integration.md` 第 8 節驗收測試逐項驗證。

## 安全檢查（commit 前）

- [ ] 沒有真實 Token、API Key、密碼
- [ ] 沒有私密聊天室 ID、裝置 ID、真實 tailnet／區網主機名
- [ ] 沒有個人資料（地址、證件號碼、取票代碼、訂單編號）
- [ ] 所有範例值都是 `<PLACEHOLDER>` 或 `example` 字樣
