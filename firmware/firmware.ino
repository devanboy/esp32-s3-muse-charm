// ============================================================================
// Muse Pin — Waveshare ESP32-S3-Touch-LCD-1.83 Firmware
// Architecture:
//   Core 1: State machine, 12fps PSRAM JPEG animator, Touch/Buttons, Audio VAD
//   Core 0: Background Wi-Fi fuzzy-connect + Verified-TLS Relay upload/long-poll
// ============================================================================

#include <Arduino.h>
#include <Wire.h>
#include <esp_sleep.h>
#include <driver/rtc_io.h>
#include <driver/usb_serial_jtag.h>

#include "board_config.h"
#include "config.h"
#include "secrets.h"
#include "flash_assets.h"
#include "axp2101_pmic.h"
#include "audio_codec.h"
#include "touch_cst816.h"
#include "display_ui.h"
#include "anim_player.h"
#include "wifi_manager.h"
#include "relay_client.h"

// ---- State Machine ----
enum class PinState {
    WAKE_ANIMATION,
    IDLE,
    LISTENING,
    UPLOADING,
    THINKING,
    SHOW_REPLY_CELEBRATE,
    SHOW_REPLY_TEXT,
    ERROR_STATE,
    AUTO_SLEEP
};

static PinState s_state = PinState::WAKE_ANIMATION;
static uint32_t s_stateEnterMs = 0;
static uint32_t s_lastActivityMs = 0;
static uint32_t s_bootMs = 0;

// Cached telemetry
static int  s_batPct = -1;
static bool s_batCharging = false;
static uint32_t s_lastBatPollMs = 0;

// Current request & reply state
static String s_currentRequestId;
static bool   s_hasRetryableAudio = false;
static String s_errorTitle;
static String s_errorDetail;
static bool   s_errorAllowRetry = false;
static std::vector<String> s_replyPages;
static int    s_replyPageIdx = 0;
static bool   s_replyMuteVisible = false;

// Background network worker task communication (Core 0 -> Core 1)
enum class NetJobKind { NONE, UPLOAD_AND_POLL, POLL_ONLY };
static volatile NetJobKind s_netJob = NetJobKind::NONE;
static volatile bool s_netCancel = false;
static volatile bool s_netDone = false;
static volatile bool s_netSuccess = false;
static volatile bool s_netInThinkingPhase = false;
static volatile bool s_netRetryable = false;
static String s_netErrTitle;
static String s_netErrDetail;
static String s_netReplyText;
static std::vector<String> s_netReplyPages;
static uint8_t *s_netTtsBuf = nullptr;
static size_t   s_netTtsLen = 0;
static SemaphoreHandle_t s_netMutex = nullptr;
static TaskHandle_t s_netTaskHandle = nullptr;
static TaskHandle_t s_sdPreloadHandle = nullptr;
static volatile bool s_sdPreloadDone = false;

// Button debounce (BOOT = GPIO0, active LOW)
static bool s_bootLastHigh = true;
static uint32_t s_bootPressMs = 0;

// ---- Helpers ----
static WifiUiDot getWifiDot() {
    switch (wifiMgr.getState()) {
        case WifiNetState::ONLINE_RELAY_OK:          return WifiUiDot::ONLINE_OK;
        case WifiNetState::CONNECTING:
        case WifiNetState::CONNECTED_CHECKING_RELAY: return WifiUiDot::CONNECTING;
        default:                                     return WifiUiDot::OFFLINE;
    }
}

static void refreshBattery(bool force = false) {
    uint32_t now = millis();
    if (!force && now - s_lastBatPollMs < 3000) return;
    s_lastBatPollMs = now;
    if (!pmic.isPresent()) {
        // Auto-retry PMIC init if I2C was still settling at early boot
        pmic.begin();
    }
    if (pmic.isPresent()) {
        s_batPct = pmic.getBatteryPercent();
        s_batCharging = pmic.isCharging();
    }
}

static void enterState(PinState next) {
    s_state = next;
    s_stateEnterMs = millis();
    s_lastActivityMs = s_stateEnterMs;

    switch (next) {
        case PinState::WAKE_ANIMATION:
            animPlayer.setAnimation(AnimId::WAKING, false);
            break;
        case PinState::IDLE:
            audio.stopTts();
            s_replyMuteVisible = false;
            animPlayer.setAnimation(AnimId::IDLE, true);
            break;
        case PinState::LISTENING:
            animPlayer.setAnimation(AnimId::IDLE, true);
            break;
        case PinState::UPLOADING:
            animPlayer.setAnimation(AnimId::MAKING, true);
            break;
        case PinState::THINKING:
            animPlayer.setAnimation(AnimId::WORKING, true);
            break;
        case PinState::SHOW_REPLY_CELEBRATE:
            animPlayer.setAnimation(AnimId::CELEBRATE, false);
            audio.playChime(ChimeType::REPLY_READY);
            break;
        case PinState::SHOW_REPLY_TEXT: {
            if (s_replyPages.empty()) s_replyPages.push_back("（無回覆內容）");
            s_replyPageIdx = 0;
            // Start downloaded MP3 TTS reply if available
            uint8_t *ttsBuf = nullptr;
            size_t   ttsLen = 0;
            xSemaphoreTake(s_netMutex, portMAX_DELAY);
            ttsBuf = s_netTtsBuf;
            ttsLen = s_netTtsLen;
            s_netTtsBuf = nullptr;
            s_netTtsLen = 0;
            xSemaphoreGive(s_netMutex);
            if (ttsBuf && ttsLen > 0) {
                s_replyMuteVisible = audio.startTtsMp3(ttsBuf, ttsLen);
            } else {
                s_replyMuteVisible = false;
            }
            displayUi.renderReplyPage(s_replyPages[0].c_str(), 0, (int)s_replyPages.size(),
                                      getWifiDot(), s_batPct, s_batCharging, s_replyMuteVisible);
            break;
        }
        case PinState::ERROR_STATE:
            audio.playChime(ChimeType::ERROR_TONE);
            displayUi.renderErrorScreen(AVATAR_STATIC_JPG, AVATAR_STATIC_JPG_LEN,
                                        s_errorTitle.c_str(), s_errorDetail.c_str(),
                                        s_errorAllowRetry, getWifiDot(), s_batPct, s_batCharging);
            break;
        case PinState::AUTO_SLEEP:
            audio.stopTts();
            s_replyMuteVisible = false;
            animPlayer.setAnimation(AnimId::IDLE, true);
            break;
    }
}

static void showError(const String &title, const String &detail, bool allowRetry) {
    s_errorTitle = title;
    s_errorDetail = detail;
    s_errorAllowRetry = allowRetry;
    enterState(PinState::ERROR_STATE);
}

// ---- Background SD Preload Task (does NOT block boot splash!) ----
static void sdPreloadTask(void *arg) {
    (void)arg;
    if (animPlayer.preloadAssetsFromSd()) {
        if (animPlayer.getFontData() && animPlayer.getFontLen() > 0) {
            displayUi.setExternalFont(animPlayer.getFontData(), animPlayer.getFontLen());
        }
    }
    s_sdPreloadDone = true;
    // Start Wi-Fi AFTER SD unmount & wake chime so battery never sees overlapping current spikes!
    wifiMgr.startBackground();
    vTaskDelete(nullptr);
}

// ---- Background Relay Upload + Long-Poll Task (Core 0) ----
static void netWorkerTask(void *arg) {
    (void)arg;
    for (;;) {
        if (s_netJob == NetJobKind::NONE) {
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }

        NetJobKind job = s_netJob;
        s_netCancel = false;
        s_netDone = false;
        s_netSuccess = false;
        s_netInThinkingPhase = (job == NetJobKind::POLL_ONLY);
        s_netRetryable = false;

        String reqId;
        xSemaphoreTake(s_netMutex, portMAX_DELAY);
        reqId = s_currentRequestId;
        s_netReplyText = "";
        s_netReplyPages.clear();
        xSemaphoreGive(s_netMutex);

        bool uploadOk = (job == NetJobKind::POLL_ONLY);

        // Step 1: Upload WAV with exponential backoff (reusing SAME X-Request-Id!)
        if (job == NetJobKind::UPLOAD_AND_POLL) {
            uint32_t backoffMs = 1000;
            UploadResult ures;
            for (int attempt = 1; attempt <= HTTP_MAX_RETRIES && !s_netCancel; ++attempt) {
                ures = relayClient.uploadUtteranceWav(reqId, audio.getRecordedPcm(), audio.getRecordedSamples());
                if (ures.ok) {
                    uploadOk = true;
                    reqId = ures.requestId;
                    xSemaphoreTake(s_netMutex, portMAX_DELAY);
                    s_currentRequestId = reqId;
                    xSemaphoreGive(s_netMutex);
                    break;
                }
                if (!ures.retryable) break;
                Serial.printf("[NET] Upload attempt %d failed (%s), retry in %ums\n",
                              attempt, ures.errorMsg.c_str(), (unsigned)backoffMs);
                for (uint32_t w = 0; w < backoffMs && !s_netCancel; w += 100) {
                    vTaskDelay(pdMS_TO_TICKS(100));
                }
                backoffMs *= 2;
            }

            if (!uploadOk && !s_netCancel) {
                xSemaphoreTake(s_netMutex, portMAX_DELAY);
                s_netErrTitle = "上傳失敗";
                s_netErrDetail = ures.errorMsg;
                s_netRetryable = ures.retryable;
                xSemaphoreGive(s_netMutex);
                s_netSuccess = false;
                s_netJob = NetJobKind::NONE;
                s_netDone = true;
                continue;
            }
        }

        // Step 2: Long-poll GET /pin/v1/requests/{id}?wait=25
        if (uploadOk && !s_netCancel) {
            s_netInThinkingPhase = true;
            int consecutiveErrors = 0;
            uint32_t backoffMs = 1000;
            uint32_t pollStartMs = millis();

            while (!s_netCancel) {
                // Hard safety ceiling: 180s total thinking timeout
                if (millis() - pollStartMs > 180000UL) {
                    xSemaphoreTake(s_netMutex, portMAX_DELAY);
                    s_netErrTitle = "回覆逾時";
                    s_netErrDetail = "請稍後再試或查看副聊天室";
                    s_netRetryable = true;
                    xSemaphoreGive(s_netMutex);
                    break;
                }

                PollResult pres = relayClient.pollRequest(reqId, HTTP_POLL_WAIT_SEC);
                if (s_netCancel) break;

                if (pres.ok) {
                    consecutiveErrors = 0;
                    backoffMs = 1000;

                    if (pres.status == "done") {
                        // Download TTS MP3 (even if tts_url is initially null while edge-tts is finishing!)
                        uint8_t *ttsBuf = nullptr;
                        size_t   ttsLen = 0;
                        if (!s_netCancel) {
                            String ttsPath = (pres.ttsUrl.length() > 0)
                                ? pres.ttsUrl
                                : (String("/pin/v1/requests/") + reqId + "/tts.mp3");
                            relayClient.downloadTtsMp3(ttsPath, &ttsBuf, ttsLen);
                        }
                        xSemaphoreTake(s_netMutex, portMAX_DELAY);
                        s_netReplyText = pres.replyText;
                        s_netReplyPages = pres.pages;
                        if (s_netTtsBuf) { heap_caps_free(s_netTtsBuf); s_netTtsBuf = nullptr; s_netTtsLen = 0; }
                        s_netTtsBuf = ttsBuf;
                        s_netTtsLen = ttsLen;
                        xSemaphoreGive(s_netMutex);
                        s_netSuccess = true;
                        break;
                    }
                    // status == "thinking": immediately issue next long-poll
                    continue;
                }

                consecutiveErrors++;
                if (!pres.retryable || consecutiveErrors >= HTTP_MAX_RETRIES) {
                    xSemaphoreTake(s_netMutex, portMAX_DELAY);
                    s_netErrTitle = "等待回覆失敗";
                    s_netErrDetail = pres.errorMsg;
                    s_netRetryable = pres.retryable;
                    xSemaphoreGive(s_netMutex);
                    break;
                }

                Serial.printf("[NET] Poll error #%d (%s), backoff %ums\n",
                              consecutiveErrors, pres.errorMsg.c_str(), (unsigned)backoffMs);
                for (uint32_t w = 0; w < backoffMs && !s_netCancel; w += 100) {
                    vTaskDelay(pdMS_TO_TICKS(100));
                }
                backoffMs = min(backoffMs * 2, (uint32_t)8000);
            }
        }

        s_netJob = NetJobKind::NONE;
        s_netDone = true;
    }
}

// ---- Low-Power Sleep / Power-Off ----
static void enterLightSleepTest() {
    Serial.println("[PWR] Entering screen-off Light Sleep (touch disabled; wake via BOOT GPIO0)...");
    Serial.flush();
    displayUi.displayOff();
    audio.setSpeakerEnabled(false);
    animPlayer.unmountSd();
    // Hold CST816D in reset during sleep to save power and disable touch wake
    digitalWrite(PIN_TP_RST, LOW);

    gpio_wakeup_enable((gpio_num_t)PIN_BTN_BOOT, GPIO_INTR_LOW_LEVEL);
    esp_sleep_enable_gpio_wakeup();
    esp_light_sleep_start();

    Serial.println("[PWR] Woke from Light Sleep!");
    displayUi.displayOn();
    // Re-enable touch controller ONLY after display is back on
    digitalWrite(PIN_TP_RST, HIGH);
    delay(50);
    touch.begin();
    enterState(PinState::IDLE);
}

static void enterDeepSleepNow(bool useAxpShutdown) {
    Serial.printf("[PWR] Shutting down peripherals (mode=%s)...\n",
                  useAxpShutdown ? "AXP2101_POWEROFF" : "ESP32_DEEP_SLEEP");
    Serial.flush();

    s_netCancel = true;
    audio.end();
    animPlayer.unmountSd();
    displayUi.displayOff();
    wifiMgr.stop();
    pmic.setMicRailEnabled(false);

    // Put QMI8658 IMU (0x6B) into power-down mode (CTRL7 = 0x00)
    Wire.beginTransmission(I2C_ADDR_QMI8658);
    Wire.write(0x08);
    Wire.write(0x00);
    Wire.endTransmission(true);

    // Drive LCD backlight, speaker PA, and touch reset LOW
    ledcDetach(PIN_LCD_BL);
    pinMode(PIN_LCD_BL, OUTPUT);
    digitalWrite(PIN_LCD_BL, LOW);
    pinMode(PIN_AUDIO_PA_CTRL, OUTPUT);
    digitalWrite(PIN_AUDIO_PA_CTRL, LOW);
    pinMode(PIN_TP_RST, OUTPUT);
    digitalWrite(PIN_TP_RST, LOW);
    delay(30);

    if (useAxpShutdown) {
        // True AXP2101 hardware power-off: cuts ALL 3.3V rails (DC1/ALDO/BLDO/DLDO -> 0V, ~20uA standby!)
        // Battery charging still works over USB; press PWR button (~128ms) to wake cleanly.
        pmic.powerOff();
        // If power stays up for any reason, fall through to hardened ESP32 Deep Sleep
    }

    // Fallback ESP32 Deep Sleep: latch peripheral-off GPIOs so they don't float during deep sleep
    gpio_hold_en((gpio_num_t)PIN_LCD_BL);
    gpio_hold_en((gpio_num_t)PIN_AUDIO_PA_CTRL);
    gpio_hold_en((gpio_num_t)PIN_TP_RST);
    gpio_deep_sleep_hold_en();

    // Configure RTC GPIO wake source: BOOT button (GPIO0) only.
    // Touch wake is disabled for lower standby power; PWR button wakes via AXP2101 power-on.
    rtc_gpio_pullup_en((gpio_num_t)PIN_BTN_BOOT);
    rtc_gpio_pulldown_dis((gpio_num_t)PIN_BTN_BOOT);

    const uint64_t wakeMask = (1ULL << PIN_BTN_BOOT);
    esp_sleep_enable_ext1_wakeup(wakeMask, ESP_EXT1_WAKEUP_ANY_LOW);

    Serial.println("[PWR] Entering ESP32-S3 Deep Sleep now. Press BOOT or PWR button to wake.");
    Serial.flush();
    delay(20);
    esp_deep_sleep_start();
}

// ---- Actions ----
static void startListeningFlow() {
    s_lastActivityMs = millis();
    // Guarantee AXP2101 ALDO1 (3.3V MIC rail) is ON before activating ES7210!
    pmic.setMicRailEnabled(true);
    audio.playChime(ChimeType::LISTEN_START);
    touch.clearPending();
    if (!audio.startRecording()) {
        showError("麥克風啟動失敗", "請確認 ES7210 / ALDO1", false);
        return;
    }
    touch.clearPending();
    enterState(PinState::LISTENING);
}

static void finishRecordingAndUpload() {
    audio.stopRecording();
    audio.playChime(ChimeType::LISTEN_STOP);
    touch.clearPending();

    uint32_t durMs = audio.getRecordedDurationMs();
    if (durMs < AUDIO_MIN_RECORD_MS) {
        Serial.printf("[REC] Too short (%ums)\n", (unsigned)durMs);
        showError("錄音太短", "請再點按一次並說話", false);
        return;
    }
    // Note: allow manual stop to upload even if voice was quiet (only reject if auto-stopped with 0 speech)
    if (!audio.hasSpeechDetected() && durMs >= AUDIO_PRE_SPEECH_TIMEOUT_MS - 500) {
        showError("未偵測到語音", "請靠近麥克風再試一次", false);
        return;
    }

    s_currentRequestId = RelayClient::generateUuidV4();
    s_hasRetryableAudio = true;

    // If Wi-Fi is offline, save WAV to SD offline queue instead of failing!
    if (!wifiMgr.isWifiConnected()) {
        bool saved = animPlayer.saveOfflineWav(s_currentRequestId.c_str(),
                                               audio.getRecordedPcm(),
                                               audio.getRecordedSamples());
        if (saved) {
            showError("目前離線已暫存", "連上 devan 網路後自動上傳", false);
        } else {
            showError("找不到 devan 網路", "且無法寫入 SD 卡暫存", true);
        }
        return;
    }

    enterState(PinState::UPLOADING);
    s_netJob = NetJobKind::UPLOAD_AND_POLL;
}

// ---- Hardware Bring-up & Phase 0 Serial Console ----
static void handleSerialConsole() {
    if (!Serial.available()) return;
    char c = (char)Serial.read();
    switch (c) {
        case '?':
        case 'h':
            Serial.println("\n=== Muse Pin Hardware & Power Test Console ===");
            Serial.println(" i : I2C bus scan (expect 0x15 CST816, 0x18 ES8311, 0x34 AXP2101, 0x40 ES7210)");
            Serial.println(" p : Dump AXP2101 PMIC battery/VBUS telemetry");
            Serial.println(" b : Play speaker test chime (ES8311 + PA_CTRL)");
            Serial.println(" m : Run 2-second ES7210 dual-mic RMS diagnostic");
            Serial.println(" r : Test Relay GET /healthz (verified TLS)");
            Serial.println(" w : Trigger Wi-Fi reconnect");
            Serial.println(" 1 : Enter screen-off Light Sleep (measure current)");
            Serial.println(" 2 : Enter ESP32 Deep Sleep (measure current)");
            Serial.println(" 3 : Execute AXP2101 Hardware PowerOff (measure current)");
            Serial.println(" f : Show free Heap / PSRAM / SD status");
            break;
        case 'i': {
            Serial.println("[I2C] Scanning SDA=15 SCL=14...");
            int found = 0;
            for (uint8_t addr = 1; addr < 127; ++addr) {
                Wire.beginTransmission(addr);
                if (Wire.endTransmission() == 0) {
                    Serial.printf("  Found 0x%02X\n", addr);
                    found++;
                }
            }
            Serial.printf("[I2C] Scan complete (%d devices)\n", found);
            break;
        }
        case 'p':
            pmic.dumpStatus();
            break;
        case 'b':
            Serial.println("[TEST] Playing speaker chime...");
            audio.playChime(ChimeType::REPLY_READY);
            break;
        case 'm':
            pmic.setMicRailEnabled(true);
            audio.runMicDiag(2000);
            break;
        case 'v': {
            Serial.println("[TEST] Voice loopback: recording 2.5s -> playing back on speaker...");
            if (audio.startRecording()) {
                delay(2500);
                audio.stopRecording();
                size_t n = audio.getRecordedSamples();
                if (n > 0 && audio.getRecordedPcm()) {
                    audio.playPcmMono16k(audio.getRecordedPcm(), n);
                }
            }
            break;
        }
        case 'x': {
            Serial.println("[DIAG] Raw AXP2101 (0x34) register dump (endTx false vs true):");
            const uint8_t regs[] = {0x00, 0x01, 0x03, 0x18, 0x30, 0x34, 0x35, 0x38, 0x39, 0x80, 0x82, 0x90, 0x92, 0xA4};
            for (uint8_t r : regs) {
                Wire.beginTransmission(I2C_ADDR_AXP2101);
                Wire.write(r);
                uint8_t e1 = Wire.endTransmission(false);
                size_t n1 = Wire.requestFrom((uint8_t)I2C_ADDR_AXP2101, (uint8_t)1, (uint8_t)true);
                uint8_t v1 = (n1 == 1) ? Wire.read() : 0xEE;
                Serial.printf("  reg 0x%02X -> e=%u n=%u val=0x%02X\n", r, e1, (unsigned)n1, v1);
            }
            break;
        }
        case 'r': {
            String ver; int q = 0;
            bool ok = relayClient.checkHealthz(ver, q);
            Serial.printf("[TEST] /healthz -> %s (ver=%s, queue=%d)\n", ok ? "OK" : "FAIL", ver.c_str(), q);
            break;
        }
        case 'w':
            wifiMgr.triggerReconnect();
            break;
        case '1':
            enterLightSleepTest();
            break;
        case '2':
            enterDeepSleepNow(false);
            break;
        case '3':
            enterDeepSleepNow(true);
            break;
        case 'f':
            Serial.printf("[MEM] FreeHeap=%u KB, FreePSRAM=%u KB, SD_Loaded=%d, WifiState=%d\n",
                          (unsigned)(ESP.getFreeHeap() / 1024),
                          (unsigned)(ESP.getFreePsram() / 1024),
                          animPlayer.isSdLoaded() ? 1 : 0,
                          (int)wifiMgr.getState());
            break;
        default:
            break;
    }
}

static bool pollBootButtonClicked() {
    bool high = (digitalRead(PIN_BTN_BOOT) == HIGH);
    bool clicked = false;
    if (s_bootLastHigh && !high) {
        s_bootPressMs = millis();
    } else if (!s_bootLastHigh && high) {
        if (millis() - s_bootPressMs >= 30) {
            clicked = true;
        }
    }
    s_bootLastHigh = high;
    return clicked;
}

// ============================================================================
// Setup & Main Loop
// ============================================================================
// Recover stuck I2C bus if MCU reset mid-transaction
static void recoverI2cBus() {
    pinMode(PIN_I2C_SDA, INPUT_PULLUP);
    pinMode(PIN_I2C_SCL, OUTPUT_OPEN_DRAIN);
    digitalWrite(PIN_I2C_SCL, HIGH);
    delayMicroseconds(10);
    for (int i = 0; i < 9; ++i) {
        digitalWrite(PIN_I2C_SCL, LOW);
        delayMicroseconds(10);
        digitalWrite(PIN_I2C_SCL, HIGH);
        delayMicroseconds(10);
    }
    pinMode(PIN_I2C_SDA, OUTPUT_OPEN_DRAIN);
    digitalWrite(PIN_I2C_SDA, LOW);
    delayMicroseconds(10);
    digitalWrite(PIN_I2C_SDA, HIGH);
    delayMicroseconds(10);
}

void setup() {
    s_bootMs = millis();
    // Release any GPIO holds from fallback deep sleep before re-initializing peripherals
    gpio_deep_sleep_hold_dis();
    gpio_hold_dis((gpio_num_t)PIN_LCD_BL);
    gpio_hold_dis((gpio_num_t)PIN_AUDIO_PA_CTRL);
    gpio_hold_dis((gpio_num_t)PIN_TP_RST);

    Serial.begin(115200);
    // Do NOT block waiting for USB Serial so battery boot is instant!
    delay(40);
    Serial.printf("\n\n=== Muse Pin v%s (Waveshare ESP32-S3-Touch-LCD-1.83) ===\n", MUSE_FW_VERSION);

    pinMode(PIN_BTN_BOOT, INPUT_PULLUP);
    pinMode(PIN_BTN_PWR, INPUT_PULLUP);

    // 1. Hardware-reset CST816D touch controller FIRST so it releases the shared I2C bus!
    pinMode(PIN_TP_RST, OUTPUT);
    digitalWrite(PIN_TP_RST, LOW);
    delay(15);
    digitalWrite(PIN_TP_RST, HIGH);
    delay(60);

    // 2. I2C bus init (100kHz) + AXP2101 PMIC (enables DC1=3.3V & ALDO1=3.3V for MIC!)
    Wire.begin(PIN_I2C_SDA, PIN_I2C_SCL, I2C_FREQ_HZ);
    delay(20);
    pmic.begin();
    refreshBattery(true);

    // 2. Display up IMMEDIATELY + show Flash waking_first.jpg (guaranteed <200ms!)
    displayUi.begin();
    displayUi.renderAnimFrame(WAKING_FIRST_JPG, WAKING_FIRST_JPG_LEN,
                              "喚醒中…", WifiUiDot::CONNECTING, s_batPct, s_batCharging);
    Serial.printf("[BOOT] First frame visible in %ums!\n", (unsigned)(millis() - s_bootMs));

    // 3. Touch + Audio codec init FIRST, play ONE clean wake chime BEFORE SD & Wi-Fi peak loads!
    //    (Staggering Speaker PA -> SD mount -> Wi-Fi RF eliminates battery brownout reboots!)
    touch.begin();
    audio.begin();
    audio.playChime(ChimeType::WAKE);

    // 4. Start background SD preload + net worker (Wi-Fi starts right after SD finishes & unmounts)
    s_netMutex = xSemaphoreCreateMutex();
    xTaskCreatePinnedToCore(sdPreloadTask, "sd_preload", 8192, nullptr, 2, &s_sdPreloadHandle, 0);
    xTaskCreatePinnedToCore(netWorkerTask, "relay_net", 16384, nullptr, 1, &s_netTaskHandle, 0);

    enterState(PinState::WAKE_ANIMATION);
    pmic.dumpStatus();
    Serial.println("[BOOT] Ready! Type '?' in Serial monitor for hardware test menu.");
}

void loop() {
    handleSerialConsole();
    refreshBattery();

    uint32_t now = millis();
    TouchEvent tev = touch.poll();
    bool bootClicked = pollBootButtonClicked();
    bool pwrShort = pmic.pollPwrKeyShortPress();

    if (tev.type != TouchEventType::NONE || bootClicked) {
        s_lastActivityMs = now;
    }

    // Short press on PWR button -> immediate screen-off & hardware power-off (like a phone power key)
    if (pwrShort && s_state != PinState::AUTO_SLEEP) {
        Serial.println("[PWR] PWR short press -> immediate power-off");
        enterDeepSleepNow(AUTO_SLEEP_USE_AXP_POWEROFF != 0);
    }

    switch (s_state) {
        case PinState::WAKE_ANIMATION: {
            bool changed = false;
            FrameSlice f = animPlayer.getCurrentFrame(changed);
            if (changed) {
                const char *lbl = s_sdPreloadDone ? "早安！" : "喚醒中…";
                displayUi.renderAnimFrame(f.data, f.len, lbl, getWifiDot(), s_batPct, s_batCharging);
            }
            // Wait smoothly until SD preload completes + wake animation plays (max 8.5s ceiling)
            uint32_t wakeElapsed = millis() - s_stateEnterMs;
            if ((s_sdPreloadDone && (wakeElapsed >= 4500 || animPlayer.isFinished())) || wakeElapsed >= 8500) {
                enterState(PinState::IDLE);
            }
            if (tev.type == TouchEventType::TAP || bootClicked) {
                startListeningFlow();
            }
            break;
        }

        case PinState::IDLE: {
            bool changed = false;
            FrameSlice f = animPlayer.getCurrentFrame(changed);
            if (changed) {
                const char *lbl = "點按說話";
                if (wifiMgr.getState() == WifiNetState::NO_MATCHING_AP) {
                    lbl = "找不到 devan 網路";
                } else if (wifiMgr.getState() == WifiNetState::MISSING_PASSWORD) {
                    lbl = "請設定 Wi-Fi 密碼";
                }
                displayUi.renderAnimFrame(f.data, f.len, lbl, getWifiDot(), s_batPct, s_batCharging);
            }

            // If online and SD has queued offline WAVs, auto-upload one!
            static uint32_t lastQueueCheckMs = 0;
            if (wifiMgr.isRelayHealthy() && s_sdPreloadDone && (now - lastQueueCheckMs > 10000)) {
                lastQueueCheckMs = now;
                if (animPlayer.hasOfflineQueue() && audio.getRecordedPcmMutable()) {
                    String qUuid;
                    size_t qSamples = 0;
                    if (animPlayer.popOfflineWav(qUuid, audio.getRecordedPcmMutable(),
                                                 audio.getMaxSamples(), qSamples)) {
                        audio.setRecordedSamples(qSamples);
                        s_currentRequestId = qUuid;
                        s_hasRetryableAudio = true;
                        Serial.printf("[QUEUE] Auto-uploading offline WAV %s (%u samples)\n",
                                      qUuid.c_str(), (unsigned)qSamples);
                        enterState(PinState::UPLOADING);
                        s_netJob = NetJobKind::UPLOAD_AND_POLL;
                        break;
                    }
                }
            }

            if (tev.type == TouchEventType::TAP || bootClicked) {
                startListeningFlow();
                break;
            }

            // Auto sleep: 2 minutes on battery; extended 5min while USB VBUS or USB-JTAG connected
            uint32_t idleLimit = (pmic.isVbusPresent() || usb_serial_jtag_is_connected()) ? 300000UL : (uint32_t)AUTO_SLEEP_IDLE_MS;
            if (millis() - s_lastActivityMs >= idleLimit) {
                Serial.println("[IDLE] Idle timeout -> AUTO_SLEEP");
                enterState(PinState::AUTO_SLEEP);
            }
            break;
        }

        case PinState::LISTENING: {
            uint32_t elapsedMs = 0;
            uint16_t rms = 0;
            bool autoStopped = false;
            bool stillRec = audio.pollRecording(elapsedMs, rms, autoStopped);

            bool changed = false;
            FrameSlice f = animPlayer.getCurrentFrame(changed);
            if (changed) {
                char status[32];
                snprintf(status, sizeof(status), "聆聽中… %us", (unsigned)(elapsedMs / 1000));
                displayUi.renderAnimFrame(f.data, f.len, status,
                                          getWifiDot(), s_batPct, s_batCharging,
                                          rms, true /* waveform */);
            }

            // 650ms entry guard prevents touch-release bounce from immediately stopping recording
            bool userStop = (millis() - s_stateEnterMs >= 650) &&
                            (tev.type == TouchEventType::TAP || bootClicked);
            if (!stillRec || autoStopped || userStop) {
                finishRecordingAndUpload();
            }
            break;
        }

        case PinState::UPLOADING: {
            if (s_netInThinkingPhase) {
                enterState(PinState::THINKING);
                break;
            }
            if (s_netDone) {
                if (s_netSuccess) {
                    enterState(PinState::SHOW_REPLY_CELEBRATE);
                } else {
                    xSemaphoreTake(s_netMutex, portMAX_DELAY);
                    String et = s_netErrTitle, ed = s_netErrDetail;
                    bool ret = s_netRetryable;
                    xSemaphoreGive(s_netMutex);
                    showError(et, ed, ret);
                }
                break;
            }
            bool changed = false;
            FrameSlice f = animPlayer.getCurrentFrame(changed);
            if (changed) {
                displayUi.renderAnimFrame(f.data, f.len, "傳送中…",
                                          getWifiDot(), s_batPct, s_batCharging);
            }
            // Allow user to cancel via long-press or BOOT button
            if (tev.type == TouchEventType::LONG_PRESS || bootClicked) {
                s_netCancel = true;
                enterState(PinState::IDLE);
            }
            break;
        }

        case PinState::THINKING: {
            if (s_netDone) {
                if (s_netSuccess) {
                    xSemaphoreTake(s_netMutex, portMAX_DELAY);
                    if (!s_netReplyPages.empty()) {
                        // Re-wrap each server page cleanly to screen width
                        s_replyPages.clear();
                        for (const auto &sp : s_netReplyPages) {
                            auto sub = displayUi.paginateText(sp);
                            for (const auto &p : sub) s_replyPages.push_back(p);
                        }
                    } else {
                        s_replyPages = displayUi.paginateText(s_netReplyText);
                    }
                    xSemaphoreGive(s_netMutex);
                    enterState(PinState::SHOW_REPLY_CELEBRATE);
                } else {
                    xSemaphoreTake(s_netMutex, portMAX_DELAY);
                    String et = s_netErrTitle, ed = s_netErrDetail;
                    bool ret = s_netRetryable;
                    xSemaphoreGive(s_netMutex);
                    showError(et, ed, ret);
                }
                break;
            }

            // Spec: alternate working <-> making every 20s so UI never looks frozen
            uint32_t waitMs = millis() - s_stateEnterMs;
            bool useMaking = ((waitMs / THINKING_ALT_INTERVAL_MS) % 2) == 1;
            animPlayer.setAnimation(useMaking ? AnimId::MAKING : AnimId::WORKING, true);

            bool changed = false;
            FrameSlice f = animPlayer.getCurrentFrame(changed);
            if (changed) {
                char status[36];
                snprintf(status, sizeof(status), "Muse 思考中… %us", (unsigned)(waitMs / 1000));
                displayUi.renderAnimFrame(f.data, f.len, status,
                                          getWifiDot(), s_batPct, s_batCharging);
            }
            if (tev.type == TouchEventType::LONG_PRESS || bootClicked) {
                s_netCancel = true;
                enterState(PinState::IDLE);
            }
            break;
        }

        case PinState::SHOW_REPLY_CELEBRATE: {
            bool changed = false;
            FrameSlice f = animPlayer.getCurrentFrame(changed);
            if (changed) {
                displayUi.renderAnimFrame(f.data, f.len, "回覆完成！",
                                          getWifiDot(), s_batPct, s_batCharging);
            }
            if ((millis() - s_stateEnterMs >= CELEBRATE_ANIM_DURATION_MS) ||
                tev.type == TouchEventType::TAP || bootClicked) {
                enterState(PinState::SHOW_REPLY_TEXT);
            }
            break;
        }

        case PinState::SHOW_REPLY_TEXT: {
            // Keep device awake while Muse TTS voice is speaking
            if (audio.isTtsPlaying()) {
                s_lastActivityMs = now;
            } else if (s_replyMuteVisible) {
                // Voice finished naturally -> hide the Mute circular button cleanly
                s_replyMuteVisible = false;
                displayUi.renderReplyPage(s_replyPages[s_replyPageIdx].c_str(),
                                          s_replyPageIdx, (int)s_replyPages.size(),
                                          getWifiDot(), s_batPct, s_batCharging, false);
            }

            bool nextPage = false;
            bool prevPage = false;
            if (bootClicked) {
                nextPage = true;
            } else if (tev.type == TouchEventType::SWIPE_LEFT) {
                nextPage = true;
            } else if (tev.type == TouchEventType::SWIPE_RIGHT) {
                prevPage = true;
            } else if (tev.type == TouchEventType::TAP) {
                // V2.1: Check circular Mute button directly above Next-Page button (cx=204, cy=196, r=22)
                if (s_replyMuteVisible && tev.x >= 172 && tev.y >= 166 && tev.y <= 222) {
                    audio.stopTts();
                    s_replyMuteVisible = false;
                    displayUi.renderReplyPage(s_replyPages[s_replyPageIdx].c_str(),
                                              s_replyPageIdx, (int)s_replyPages.size(),
                                              getWifiDot(), s_batPct, s_batCharging, false);
                } else if (tev.x < 72 && tev.y >= 195 && s_replyPageIdx > 0) {
                    // Left "1/3" area -> previous page
                    prevPage = true;
                } else {
                    // Right Facebook-blue circular button (▶▶ / ↩) or body tap -> next page / return
                    nextPage = true;
                }
            }

            if (prevPage && s_replyPageIdx > 0) {
                s_replyPageIdx--;
                displayUi.renderReplyPage(s_replyPages[s_replyPageIdx].c_str(),
                                          s_replyPageIdx, (int)s_replyPages.size(),
                                          getWifiDot(), s_batPct, s_batCharging, s_replyMuteVisible);
            } else if (nextPage) {
                if (s_replyPageIdx + 1 < (int)s_replyPages.size()) {
                    s_replyPageIdx++;
                    displayUi.renderReplyPage(s_replyPages[s_replyPageIdx].c_str(),
                                              s_replyPageIdx, (int)s_replyPages.size(),
                                              getWifiDot(), s_batPct, s_batCharging, s_replyMuteVisible);
                } else {
                    // Finished reading all pages -> stop any playing voice & return to IDLE
                    enterState(PinState::IDLE);
                    break;
                }
            }

            if (millis() - s_lastActivityMs >= AUTO_SLEEP_REPLY_MS) {
                enterState(PinState::AUTO_SLEEP);
            }
            break;
        }

        case PinState::ERROR_STATE: {
            bool doRetry = false;
            bool doBack = false;

            if (bootClicked) {
                if (s_errorAllowRetry) doRetry = true;
                else doBack = true;
            } else if (tev.type == TouchEventType::TAP) {
                if (s_errorAllowRetry && tev.y >= 220 && tev.x < 120) {
                    doRetry = true;
                } else {
                    doBack = true;
                }
            }

            if (doRetry && s_hasRetryableAudio) {
                if (wifiMgr.isWifiConnected()) {
                    enterState(PinState::UPLOADING);
                    // Idempotent retry: reuses the SAME s_currentRequestId!
                    s_netJob = NetJobKind::UPLOAD_AND_POLL;
                } else {
                    wifiMgr.triggerReconnect();
                    enterState(PinState::IDLE);
                }
            } else if (doBack) {
                enterState(PinState::IDLE);
            } else if (millis() - s_lastActivityMs >= AUTO_SLEEP_IDLE_MS) {
                enterState(PinState::AUTO_SLEEP);
            }
            break;
        }

        case PinState::AUTO_SLEEP: {
            // Spec: play idle ~1s before turning screen off, stop decoding & unmount SD
            bool changed = false;
            FrameSlice f = animPlayer.getCurrentFrame(changed);
            if (changed) {
                displayUi.renderAnimFrame(f.data, f.len, "休眠中…",
                                          getWifiDot(), s_batPct, s_batCharging);
            }
            if (millis() - s_stateEnterMs >= SLEEP_PRE_IDLE_MS) {
                enterDeepSleepNow(AUTO_SLEEP_USE_AXP_POWEROFF != 0);
            }
            if (tev.type == TouchEventType::TAP || bootClicked) {
                enterState(PinState::IDLE);
            }
            break;
        }
    }

    delay(5);
}
