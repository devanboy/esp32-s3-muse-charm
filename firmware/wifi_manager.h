#pragma once
#include <Arduino.h>

enum class WifiNetState {
    CONNECTING,
    CONNECTED_CHECKING_RELAY,
    ONLINE_RELAY_OK,
    NO_MATCHING_AP,
    AUTH_OR_CONNECT_FAILED,
    RELAY_UNREACHABLE,
    MISSING_PASSWORD
};

class WifiManager {
public:
    void startBackground();
    void stop();

    WifiNetState getState() const { return _state; }
    bool isWifiConnected() const;
    bool isRelayHealthy() const { return _state == WifiNetState::ONLINE_RELAY_OK; }
    String getConnectedSsid() const;
    void triggerReconnect();

private:
    volatile WifiNetState _state = WifiNetState::CONNECTING;
    volatile bool _reconnectRequested = false;
    volatile bool _stopRequested = false;
    TaskHandle_t _taskHandle = nullptr;
    String _connectedSsid;

    static void wifiTaskEntry(void *arg);
    void runTask();
    bool hasValidPassword() const;
    bool trySavedNvs();
    bool scanAndConnectFuzzy();
    bool connectToAp(const String &ssid, const uint8_t *bssid, int32_t channel);
    void saveLastApToNvs(const String &ssid, const uint8_t *bssid);
    void syncTimeAndVerifyRelay();
};

extern WifiManager wifiMgr;
