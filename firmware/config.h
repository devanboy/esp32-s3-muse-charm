#pragma once
#include "secrets.h"

// ============================================================================
// Muse Pin — Non-Secret Runtime Configuration
// (Personal RELAY_BASE_URL / RELAY_HOST / WIFI_SSID_KEYWORD are set in secrets.h)
// ============================================================================

#define MUSE_FW_VERSION             "2.2.1"
#define MUSE_DEVICE_ID              "muse-pin-01"

// Relay HTTPS Base URL (Tailscale Funnel -> Home PC 127.0.0.1:8788)
#ifndef RELAY_BASE_URL
#define RELAY_BASE_URL              "https://your-host.tailnet.ts.net"
#endif
#ifndef RELAY_HOST
#define RELAY_HOST                  "your-host.tailnet.ts.net"
#endif
#define RELAY_PORT                  443

// Wi-Fi Fuzzy Match Rule (case-insensitive substring match)
#ifndef WIFI_SSID_KEYWORD
#define WIFI_SSID_KEYWORD           "your-wifi-keyword"
#endif
#define WIFI_CONNECT_TIMEOUT_MS     8000      // Per-AP connect timeout
#define WIFI_MAX_FALLBACK_APS       5         // Max APs tried per scan pass
#define WIFI_RETRY_INTERVAL_MS      15000     // Re-scan interval when disconnected

// HTTP / Long-poll Timeouts
#define HTTP_HEALTHZ_TIMEOUT_MS     10000
#define HTTP_UPLOAD_TIMEOUT_MS      35000     // Spec: >= 30s (STT takes ~2-3s)
#define HTTP_POLL_WAIT_SEC          25        // Spec: ?wait=25
#define HTTP_POLL_TIMEOUT_MS        35000     // Spec: 35s for 25s long-poll
#define HTTP_MAX_RETRIES            3

// Audio Recording Parameters (Spec: 16kHz mono 16-bit, max 45s, ~1.2-1.5s silence stop)
#define AUDIO_SAMPLE_RATE           16000
#define AUDIO_MAX_RECORD_SEC        45
#define AUDIO_MIN_RECORD_MS         450       // Reject accidental tiny taps
#define AUDIO_SILENCE_STOP_MS       1500      // Auto-stop after 1.5s of post-speech silence
#define AUDIO_PRE_SPEECH_TIMEOUT_MS 12000     // Wait up to 12s for user to begin speaking
#define AUDIO_VAD_RMS_THRESHOLD     350       // Minimum speech RMS floor (calibrated for 8x digital gain)
#define AUDIO_MAX_UPLOAD_BYTES      (5 * 1024 * 1024)

// UI & Animation Timing
#define ANIM_FPS                    12
#define ANIM_FRAME_INTERVAL_MS      (1000 / ANIM_FPS)  // 83ms
#define WAKE_ANIM_DURATION_MS       2500      // Play waking anim ~2.5s then IDLE
#define CELEBRATE_ANIM_DURATION_MS  1800      // Play celebrate ~1.8s before text pages
#define THINKING_ALT_INTERVAL_MS    20000     // Alternate working <-> making every 20s
#define AUTO_SLEEP_IDLE_MS          120000    // V2.1: 2 minutes idle before deep sleep
#define AUTO_SLEEP_REPLY_MS         120000    // V2.1: 2 minutes while reading reply
#define SLEEP_PRE_IDLE_MS           1000      // Spec: play idle ~1s before screen off

// Power Management Mode on Auto-Sleep:
// 0 = ESP32 Deep Sleep (leaves AXP2101 DC1=3.3V rail ON -> ~15-30mA standby; <1 day battery!)
// 1 = AXP2101 Hardware Power Off (cuts ALL 3.3V rails -> ~20uA standby; weeks of battery! Wake via PWR button)
#define AUTO_SLEEP_USE_AXP_POWEROFF 1

// Display Brightness (0..100)
#define LCD_BRIGHTNESS_ACTIVE       90
#define LCD_BRIGHTNESS_DIM          25

// SD Card Paths
#define SD_ANIM_ROOT                "/muse/anim"
#define SD_FONT_PATH                "/muse/font/tc18.mbf"
#define SD_QUEUE_DIR                "/muse/queue"
