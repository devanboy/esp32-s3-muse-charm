# Part 1：ESP32-S3 程式編寫、硬體驅動與燒錄完整手冊（v2.2.0）

本文件完整記錄 **Muse Charm / Muse Pin（v2.2.0）** 在 **Waveshare ESP32-S3-Touch-LCD-1.83** 上的硬體腳位、韌體架構、關鍵硬體除錯紀錄（踩坑避雷清單）、以及從零重現編譯與燒錄的標準步驟。

---

## 1. 硬體規格與實機驗證腳位表

**開發板**：Waveshare `ESP32-S3-Touch-LCD-1.83`（ESP32-S3R8、16MB QIO Flash、8MB OPI PSRAM、240×284 圓角 IPS 觸控螢幕、內建 ES8311 喇叭 DAC + ES7210 雙麥克風 ADC + AXP2101 PMIC + microSD 卡槽）

| 子系統 | 晶片 / 介面 | 實機驗證 GPIO 腳位 | 備註 |
| :--- | :--- | :--- | :--- |
| **螢幕** | ST7789P (SPI 40MHz) | `DC=4, CS=5, SCK=6, MOSI=7, RST=38, BL=40` | `240×284`, `IPS=true`, 四角圓角需內縮 ~28px |
| **共用 I2C** | 100 kHz | `SDA=15, SCL=14` | 掛載 `0x15`(CST816D), `0x18`(ES8311), `0x34`(AXP2101), `0x40`(ES7210), `0x51`(PCF85063), `0x6B`(QMI8658) |
| **觸控** | CST816D (`0x15`) | `RST=39, INT=13` | 休眠時拉低 `TP_RST` 斷電省電；喚醒亮螢幕後再啟用 |
| **音訊 I2S** | ES8311 (`0x18`) + ES7210 (`0x40`) | `MCLK=16, BCLK=9, WS=45, DOUT=8, DIN=10, PA_CTRL=46` | 全雙工 `I2S_NUM_0`；`PA_CTRL=HIGH` 開啟喇叭功放 |
| **microSD** | SDMMC 1-bit | `CLK=2, CMD=1, D0=3`（SPI 備援 `CS=42`） | 必須格式化為 **FAT32**（64GB 卡用 GUIFormat / Rufus） |
| **按鍵** | 實體按鍵 | `BOOT=0`（備援深睡喚醒）, `PWR=41`（接 AXP2101 PWRON） | **短按 PWR 鍵立即熄屏斷電 / 短按 PWR 鍵喚醒**（`v2.2.0` 全硬體斷電待機 ~20 µA） |
| **電源管理** | AXP2101 (`0x34`) | `DC1=3.3V`, **`ALDO1=3.3V`（麥克風供電！）** | 詳見下方踩坑紀錄 #4 |

---

## 2. 韌體模組架構（`firmware/`）

| 檔案 | 職責 |
| :--- | :--- |
| `firmware.ino` | 狀態機（`WAKE_ANIMATION` → `IDLE` → `LISTENING` → `UPLOADING` → `THINKING` → `SHOW_REPLY_CELEBRATE` → `SHOW_REPLY_TEXT` → `AUTO_SLEEP`）、Core 0 網路/SD 任務、Serial 測試選單（輸入 `?`） |
| `board_config.h` | Waveshare 1.83 驗證腳位與 I2C 位址常數 |
| `config.h` | 非機密設定（Relay URL、16kHz 錄音與 VAD 參數、2 分鐘休眠 `AUTO_SLEEP_IDLE_MS=120000`） |
| `secrets.example.h` | 範本檔；本機複製為 `secrets.h`（已 gitignore）填入 Wi-Fi 密碼與 Relay Bearer Token |
| `tls_certs.h` | 嚴格 TLS 憑證鏈（ISRG Root X1 + X2，涵蓋 Let's Encrypt YE1，絕不使用 `setInsecure()`） |
| `flash_assets.h` | 由 `tools/generate_assets.py` 自動產生：開機首幀 `WAKING_FIRST_JPG`、靜態頭像 `AVATAR_STATIC_JPG`、回覆頁小狐狸半顆頭 `REPLY_HEAD_JPG`（96×74）、UI 子集字型 `FLASH_FONT_MBF` |
| `audio_codec.{h,cpp}` | 全雙工 I2S（TX STD 32-bit slot + RX TDM 4×16-bit）、ES8311 無雜音開關機與和聲鈴聲、ES7210 16kHz 高優先權 FreeRTOS 零掉幀錄音、內嵌 `minimp3.h` 背景 MP3 解碼與 `<15ms` 無條件靜音停止 |
| `axp2101_pmic.{h,cpp}` | `XPowersLib` 封裝 + 開機 Page-0 恢復（`REG 0xFF=0x00`）+ 錄音前強制開啟 `ALDO1=3.3V` |
| `display_ui.{h,cpp}` | 240×284 PSRAM RGB565 雙緩衝、原生黑底 Muse Charm UI、微軟正黑體 2-bit AA 渲染與外光暈、SDF 反鋸齒 iPhone 圓角電池圖示、Facebook 藍圓形翻頁（`▶▶`/`↩`）與靜音（`🔇`）按鈕 |
| `anim_player.{h,cpp}` | 開機背景預載 5 組黑底動畫（共 300 幀，~3.2MB）與 16,712 字繁中字型（`tc18.mbf`）進 PSRAM，完成後立即卸載 SD 卡省電 |
| `wifi_manager.{h,cpp}` | NVS 快取優先 + 模糊比對 `WIFI_SSID_KEYWORD` 自動連最強訊號 AP + `WIFI_POWER_15dBm` 防電池壓降 + NTP 校時 + `/healthz` TLS 驗活 |
| `relay_client.{h,cpp}` | 原生 ESP-IDF `esp_http_client` 實作 `POST /pin/v1/utterances`（冪等 UUIDv4）、`GET /pin/v1/requests/{id}?wait=25`、以及 `GET /pin/v1/requests/{id}/tts.mp3`（遇 404 自動重試最多 3 次） |
| `minimp3.h` | Public-domain 單標頭檔 MP3 解碼器（零外部相依，不與 ESP-IDF 5.x I2S 驅動衝突） |

---

## 3. 關鍵硬體踩坑與已解決根因（切勿退回！）

這 6 個問題都在實機上完整定位並根治，後續維護請務必保留對應修正：

1. **ES7210 錄音每 16 幀有 14 幀補零（電流聲、Whisper 辨識出幻覺）**
   - **根因**：ES7210 `REG 0x08`（`MODE_CONFIG`）出廠預設值為 `0x10`（Bit 4 必須保持為 1），官方 `es7210.c` 僅清除 Bit 0。直接寫 `0x00` 會清掉 Bit 4 導致數位輸出 14/16 補零；另外 `REG 0x01` Bit 5（`MASTER_CLK_OFF`）在 Slave 模式必須維持為 `1`（寫 `0x20` 而非 `0x00`）。
   - **解法**：`initEs7210()` 寫 `0x08 = 0x10`，`setEs7210Active(true)` 寫 `0x01 = 0x20`。實測取樣轉換密度從 `2,980/s` 恢復至 **`15,700+/s`**。
2. **ESP32-S3 全雙工 `I2S_NUM_0` 混用 STD（ES8311）與 TDM（ES7210）時脈衝突**
   - **根因**：全雙工共享 BCLK/WS，STD 16-bit stereo 為 32 BCLK/frame（512 kHz），但 TDM 4-slot 16-bit 需 64 BCLK/frame（1.024 MHz）。
   - **解法**（依 Espressif `i2s_tdm_std_mixmode_guide.md`）：TX STD 設 `slot_bit_width = 32BIT, data_bit_width = 16BIT, ws_width = 32`；RX TDM 設 `total_slot = 4, slot_bit_width = 16BIT, ws_width = 32, bclk_div = 4`。兩邊嚴格對齊 **1.024 MHz BCLK**。
3. **Arduino-ESP32 4.0.0 `NetworkClientSecure::setTimeout()` 失效導致上傳中斷**
   - **解法**：全面改用 ESP-IDF 原生 `esp_http_client`（`timeout_ms = 35000`），徹底根治 3 秒逾時問題。
4. **AXP2101 偶發 `chip_id=0x08` 電量消失 & 休眠喚醒後 `ALDO1` 未開啟導致麥克風靜音**
   - **根因**：電池供電下 AXP2101 可能鎖在非 Page 0，且不可隨意呼叫 `disableDC2..5`/`disableALDO2..4` 關閉原廠電源軌；休眠關掉 `ALDO1` 後若開機初期 I2C 忙碌會漏開。
   - **解法**：開機先寫 `REG 0xFF = 0x00` 切回 Page 0、`refreshBattery()` 自動重試 `pmic.begin()`，且每次 `startListeningFlow()` 強制 read-modify-write 開啟 `ALDO1=3.3V`（保留其他 LDO 位元）。
5. **電池模式喚醒連續重啟 3 次（Brownout Reset）**
   - **根因**：開機瞬間同時啟動螢幕背光 + 喇叭功放噹聲 + SD 掛載 + Wi-Fi 滿功率掃描造成峰值電流壓降。
   - **解法**：改為嚴格分時啟動（先播一次「噹~」→ 關 PA → 掛載並預載 SD 動畫 → 卸載 SD → 最後才啟動 Wi-Fi 且限制 `WIFI_POWER_15dBm`）。
6. **`minimp3` 解碼第一幀造成 Stack Overflow 重啟**
   - **根因**：`mp3dec_decode_frame()` 在 stack 上配置 `mp3dec_scratch_t`（~16 KB）。
   - **解法**：`muse_tts` FreeRTOS 任務給予 **32 KB stack**（`32768`），並將 `mp3dec_t` 與 `pcm` 陣列配在 PSRAM。
7. **純待機（黑屏不操作）不到一天就沒電（v2.2.0 已根治）**
   - **根因**：`AUTO_SLEEP_USE_AXP_POWEROFF = 0` 時僅進入 ESP32 Deep Sleep，但 AXP2101 的 `DC1=3.3V` 與原廠 LDO 電源軌仍持續供電，導致 microSD 卡（10~25 mA）、ST7789 螢幕升壓電路、CST816D（深睡後 `TP_RST` 浮空）、QMI8658 IMU 與音訊晶片持續消耗 ~15–30 mA 暗電流。
   - **解法**：預設啟用 `AUTO_SLEEP_USE_AXP_POWEROFF = 1`，閒置 2 分鐘或短按側邊 **PWR 鍵** 時直接執行 AXP2101 硬體斷電（`REG 0x10 |= 0x01`，含 Page-0 I2C 備援），將所有 3.3V 供電完全切斷至 `0V`（待機約 **~20 µA**，可撐數週；USB 充電不受影響）；備援深睡路徑亦同步補齊 ST7789 `SLPIN (0x10)`、QMI8658 休眠（`CTRL7=0x00`）與 `gpio_hold_en` 腳位鎖定。喚醒時短按 **PWR 鍵**（128ms）即可於 1 秒內開機。

---

## 4. 從零建置、編譯與燒錄步驟

### 4.1 開發環境準備（Windows 11 / 含 ARM64）
1. 安裝 `arduino-cli`（放 `%LOCALAPPDATA%\arduino-cli\arduino-cli.exe`）。
2. 若使用者目錄含非 ASCII 字元（如 OneDrive `文件`），先將程式庫目錄改為純英文路徑：
   ```powershell
   arduino-cli config set directories.user "$env:LOCALAPPDATA\ArduinoUser"
   ```
3. 安裝 ESP32 Core 與 4 個程式庫：
   ```powershell
   arduino-cli core update-index --additional-urls https://espressif.github.io/arduino-esp32/package_esp32_index.json
   arduino-cli core install esp32:esp32
   arduino-cli lib install "GFX Library for Arduino" "JPEGDEC" "ArduinoJson" "XPowersLib"
   ```

### 4.2 設定本機機密檔
複製 `firmware/secrets.example.h` 為 `firmware/secrets.h`，填入 Wi-Fi 密碼與 Relay Bearer Token（切勿提交至 Git）。

### 4.3 產生黑底滿版素材與微軟正黑體字型（寫入 microSD 卡）
```powershell
python tools/generate_assets.py
# 插上 FAT32 格式化的 microSD 卡（假設為 D:）
powershell -ExecutionPolicy Bypass -File tools/copy_to_sd.ps1 -DriveLetter D
```
產出內容：
- `sd_card_ready/muse/anim/<state>/frame_001..060.jpg`（`idle` 自動裁邊放大為 **240×284 真滿版**；其餘 4 組維持 240×240 黑底）
- `sd_card_ready/muse/font/tc18.mbf`（微軟正黑體粗體 `msjhbd.ttc` 18px，16,712 字繁中 2-bit AA 字庫）
- `firmware/flash_assets.h`（內嵌開機首幀、回覆頁小狐狸半顆頭與 UI 字型子集）

### 4.4 編譯與燒錄
使用支援**資料傳輸**的 USB-C 線連接 ESP32-S3（若正在休眠，按一下側邊 **BOOT 鍵** 喚醒）：
```powershell
powershell -ExecutionPolicy Bypass -File tools/build_and_flash.ps1
```
**FQBN**：
```text
esp32:esp32:esp32s3:USBMode=hwcdc,CDCOnBoot=cdc,FlashSize=16M,PartitionScheme=app3M_fat9M_16MB,PSRAM=opi,FlashMode=qio,CPUFreq=240
```

### 4.5 實測數據（v2.2.0）
- **Flash / RAM**：`1,424,945 bytes`（45% App Flash），`72,252 bytes`（22% DRAM）
- **開機首幀**：`~870–920 ms`（Flash 立即顯示，不阻塞）
- **SD 預載完成**：`~6.1s`（5 組動畫 300 幀 + 1.24 MB 字庫進 PSRAM 後卸載 SD，剩餘 **`2,100 KB` PSRAM**）
- **待機功耗**：AXP2101 全域硬體斷電 **~20 µA**（短按 PWR 鍵立即熄屏斷電／短按 PWR 鍵喚醒）
- **麥克風波形**：`MIC1 15,688/s`、`MIC2 15,720/s`，0% DMA 掉幀
- **Serial 除錯指令**（115200 baud）：`?` 選單、`p` 電量狀態、`m` 麥克風 4 通道診斷、`b` 喇叭音效測試、`r` Relay `/healthz` 測試、`f` 記憶體狀態。
