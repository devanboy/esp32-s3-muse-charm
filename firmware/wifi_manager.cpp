#include "wifi_manager.h"
#include "config.h"
#include "secrets.h"
#include "relay_client.h"

#include <WiFi.h>
#include <Preferences.h>
#include <vector>
#include <algorithm>
#include <time.h>

WifiManager wifiMgr;

static const char *NVS_NS = "muse_wifi";

bool WifiManager::hasValidPassword() const {
    const char *pw = WIFI_PASSWORD_LOCAL_ONLY;
    if (!pw || pw[0] == '\0') return false;
    if (strcmp(pw, "<WIFI_PASSWORD_LOCAL_ONLY>") == 0) return false;
    return true;
}

bool WifiManager::isWifiConnected() const {
    return WiFi.status() == WL_CONNECTED;
}

String WifiManager::getConnectedSsid() const {
    return _connectedSsid;
}

void WifiManager::triggerReconnect() {
    _reconnectRequested = true;
}

void WifiManager::startBackground() {
    if (_taskHandle) return;
    _stopRequested = false;
    // Pin Wi-Fi management to Core 0 so Core 1 UI/animation is NEVER blocked
    xTaskCreatePinnedToCore(wifiTaskEntry, "muse_wifi", 8192, this, 1, &_taskHandle, 0);
}

void WifiManager::stop() {
    _stopRequested = true;
    WiFi.disconnect(true);
    WiFi.mode(WIFI_OFF);
}

void WifiManager::wifiTaskEntry(void *arg) {
    ((WifiManager *)arg)->runTask();
    vTaskDelete(nullptr);
}

bool WifiManager::connectToAp(const String &ssid, const uint8_t *bssid, int32_t channel) {
    Serial.printf("[WIFI] Trying AP '%s' (ch=%d)...\n", ssid.c_str(), (int)channel);
    WiFi.disconnect(false);
    delay(60);

    if (bssid && channel > 0) {
        WiFi.begin(ssid.c_str(), WIFI_PASSWORD_LOCAL_ONLY, channel, bssid, true);
    } else {
        WiFi.begin(ssid.c_str(), WIFI_PASSWORD_LOCAL_ONLY);
    }

    uint32_t t0 = millis();
    while (millis() - t0 < WIFI_CONNECT_TIMEOUT_MS) {
        if (_stopRequested) return false;
        wl_status_t st = WiFi.status();
        if (st == WL_CONNECTED) {
            _connectedSsid = WiFi.SSID();
            uint8_t *curBssid = WiFi.BSSID();
            saveLastApToNvs(_connectedSsid, curBssid);
            Serial.printf("[WIFI] Connected! SSID='%s' IP=%s RSSI=%d\n",
                          _connectedSsid.c_str(), WiFi.localIP().toString().c_str(), WiFi.RSSI());
            return true;
        }
        if (st == WL_CONNECT_FAILED || st == WL_NO_SSID_AVAIL) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(150));
    }
    WiFi.disconnect(false);
    return false;
}

void WifiManager::saveLastApToNvs(const String &ssid, const uint8_t *bssid) {
    Preferences prefs;
    if (prefs.begin(NVS_NS, false)) {
        prefs.putString("ssid", ssid);
        if (bssid) prefs.putBytes("bssid", bssid, 6);
        prefs.end();
    }
}

bool WifiManager::trySavedNvs() {
    Preferences prefs;
    if (!prefs.begin(NVS_NS, true)) return false;
    String savedSsid = prefs.getString("ssid", "");
    uint8_t savedBssid[6] = {0};
    bool hasBssid = (prefs.getBytes("bssid", savedBssid, 6) == 6);
    prefs.end();

    if (savedSsid.isEmpty()) return false;
    Serial.printf("[WIFI] Trying NVS saved SSID '%s'\n", savedSsid.c_str());
    return connectToAp(savedSsid, hasBssid ? savedBssid : nullptr, 0);
}

struct CandidateAp {
    String ssid;
    uint8_t bssid[6];
    int32_t rssi;
    int32_t channel;
};

static bool containsIgnoreCase(const String &haystack, const char *needle) {
    String h = haystack;
    String n = String(needle);
    h.toLowerCase();
    n.toLowerCase();
    return h.indexOf(n) >= 0;
}

bool WifiManager::scanAndConnectFuzzy() {
    Serial.printf("[WIFI] Scanning 2.4GHz APs matching '%s' (WPA2/WPA3 only)...\n", WIFI_SSID_KEYWORD);
    int n = WiFi.scanNetworks(false, false, false, 250);
    if (n <= 0) {
        Serial.println("[WIFI] Scan returned 0 APs");
        _state = WifiNetState::NO_MATCHING_AP;
        return false;
    }

    std::vector<CandidateAp> candidates;
    for (int i = 0; i < n; ++i) {
        String ssid = WiFi.SSID(i);
        wifi_auth_mode_t auth = WiFi.encryptionType(i);

        // Security rule: NEVER connect to OPEN or WEP networks; require WPA2/WPA3
        if (auth == WIFI_AUTH_OPEN || auth == WIFI_AUTH_WEP) continue;
        if (!containsIgnoreCase(ssid, WIFI_SSID_KEYWORD)) continue;

        CandidateAp ap;
        ap.ssid = ssid;
        ap.rssi = WiFi.RSSI(i);
        ap.channel = WiFi.channel(i);
        uint8_t *b = WiFi.BSSID(i);
        if (b) memcpy(ap.bssid, b, 6);
        else memset(ap.bssid, 0, 6);
        candidates.push_back(ap);
    }
    WiFi.scanDelete();

    if (candidates.empty()) {
        Serial.printf("[WIFI] No encrypted AP containing '%s' found\n", WIFI_SSID_KEYWORD);
        _state = WifiNetState::NO_MATCHING_AP;
        return false;
    }

    // Sort strongest RSSI first
    std::sort(candidates.begin(), candidates.end(),
              [](const CandidateAp &a, const CandidateAp &b) { return a.rssi > b.rssi; });

    int tries = min((int)candidates.size(), WIFI_MAX_FALLBACK_APS);
    for (int i = 0; i < tries; ++i) {
        if (_stopRequested) return false;
        Serial.printf("[WIFI] Candidate %d/%d: '%s' RSSI=%d\n",
                      i + 1, tries, candidates[i].ssid.c_str(), (int)candidates[i].rssi);
        if (connectToAp(candidates[i].ssid, candidates[i].bssid, candidates[i].channel)) {
            return true;
        }
    }

    _state = WifiNetState::AUTH_OR_CONNECT_FAILED;
    return false;
}

void WifiManager::syncTimeAndVerifyRelay() {
    _state = WifiNetState::CONNECTED_CHECKING_RELAY;

    // Kick off SNTP time sync (helpful for TLS cert date check & logging)
    configTime(8 * 3600, 0, "pool.ntp.org", "time.google.com");
    struct tm tmInfo;
    if (getLocalTime(&tmInfo, 2500)) {
        Serial.printf("[WIFI] NTP synced: %04d-%02d-%02d %02d:%02d:%02d\n",
                      tmInfo.tm_year + 1900, tmInfo.tm_mon + 1, tmInfo.tm_mday,
                      tmInfo.tm_hour, tmInfo.tm_min, tmInfo.tm_sec);
    }

    // Verify Relay TLS certificate & /healthz before sending any device token!
    String ver;
    int qDepth = 0;
    if (relayClient.checkHealthz(ver, qDepth)) {
        Serial.printf("[WIFI] Relay TLS verified OK! version=%s queue=%d\n", ver.c_str(), qDepth);
        _state = WifiNetState::ONLINE_RELAY_OK;
    } else {
        Serial.println("[WIFI] Relay /healthz failed (check home PC relay/tunnel)");
        _state = WifiNetState::RELAY_UNREACHABLE;
    }
}

void WifiManager::runTask() {
    WiFi.mode(WIFI_STA);
    // Cap TX power to 15 dBm to avoid battery voltage-sag / brownout spikes on wake
    WiFi.setTxPower(WIFI_POWER_15dBm);
    WiFi.setAutoReconnect(false);
    WiFi.setSleep(false); // Faster TLS/HTTP while active; turned off before sleep

    if (!hasValidPassword()) {
        Serial.println("[WIFI] WIFI_PASSWORD_LOCAL_ONLY not configured in secrets.h");
        _state = WifiNetState::MISSING_PASSWORD;
        return;
    }

    uint32_t lastAttemptMs = 0;
    bool firstRun = true;

    while (!_stopRequested) {
        if (!isWifiConnected() || _reconnectRequested) {
            _reconnectRequested = false;
            _state = WifiNetState::CONNECTING;

            bool ok = false;
            if (firstRun) {
                firstRun = false;
                ok = trySavedNvs();
            }
            if (!ok && !_stopRequested) {
                ok = scanAndConnectFuzzy();
            }
            if (ok && !_stopRequested) {
                syncTimeAndVerifyRelay();
            }
            lastAttemptMs = millis();
        } else if (_state == WifiNetState::RELAY_UNREACHABLE &&
                   (millis() - lastAttemptMs >= WIFI_RETRY_INTERVAL_MS)) {
            syncTimeAndVerifyRelay();
            lastAttemptMs = millis();
        }

        // Periodic retry if disconnected
        if (!isWifiConnected() && (millis() - lastAttemptMs >= WIFI_RETRY_INTERVAL_MS)) {
            _reconnectRequested = true;
        }

        vTaskDelay(pdMS_TO_TICKS(400));
    }
}
