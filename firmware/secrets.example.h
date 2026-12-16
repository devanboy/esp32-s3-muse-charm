#pragma once

// ============================================================================
// Copy this file to `secrets.h` (which is gitignored) and fill in local values.
// NEVER commit `secrets.h` or print these values to Serial logs!
// ============================================================================

// Wi-Fi credentials (fuzzy-matches any WPA2/WPA3 AP containing WIFI_SSID_KEYWORD)
#define WIFI_SSID_KEYWORD           "your-wifi-keyword"
#define WIFI_PASSWORD_LOCAL_ONLY    "<WIFI_PASSWORD_LOCAL_ONLY>"

// Home PC Relay (Tailscale Funnel HTTPS base URL + Bearer device token)
#define RELAY_BASE_URL              "https://your-host.tailnet.ts.net"
#define RELAY_HOST                  "your-host.tailnet.ts.net"
#define DEVICE_TOKEN_LOCAL_ONLY     "<DEVICE_TOKEN_LOCAL_ONLY>"
