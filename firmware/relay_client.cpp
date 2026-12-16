#include "relay_client.h"
#include "config.h"
#include "secrets.h"
#include "tls_certs.h"
#include "audio_codec.h"

#include <ArduinoJson.h>
#include <esp_http_client.h>
#include <esp_random.h>
#include <esp_heap_caps.h>

RelayClient relayClient;

bool RelayClient::hasValidToken() const {
    const char *t = DEVICE_TOKEN_LOCAL_ONLY;
    if (!t || t[0] == '\0') return false;
    if (strcmp(t, "<DEVICE_TOKEN_LOCAL_ONLY>") == 0) return false;
    return true;
}

String RelayClient::generateUuidV4() {
    uint8_t b[16];
    for (int i = 0; i < 16; i += 4) {
        uint32_t r = esp_random();
        memcpy(b + i, &r, 4);
    }
    b[6] = (b[6] & 0x0F) | 0x40;
    b[8] = (b[8] & 0x3F) | 0x80;

    char buf[40];
    snprintf(buf, sizeof(buf),
             "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
             b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7],
             b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
    return String(buf);
}

static bool writeAllEspHttp(esp_http_client_handle_t client, const uint8_t *data, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        int w = esp_http_client_write(client, (const char *)(data + sent), (int)(len - sent));
        if (w < 0) {
            return false;
        }
        if (w == 0) {
            vTaskDelay(pdMS_TO_TICKS(5));
            continue;
        }
        sent += (size_t)w;
    }
    return true;
}

static String readBodyEspHttp(esp_http_client_handle_t client, size_t maxBytes = 16384) {
    String body;
    char buf[512];
    while (body.length() < maxBytes) {
        int r = esp_http_client_read(client, buf, sizeof(buf));
        if (r < 0) {
            Serial.printf("[RELAY] esp_http_client_read err=%d\n", r);
            break;
        }
        if (r == 0) break;
        body.concat(buf, r);
    }
    return body;
}

bool RelayClient::checkHealthz(String &outVersion, int &outQueueDepth) {
    esp_http_client_config_t cfg = {};
    cfg.url = RELAY_BASE_URL "/healthz";
    cfg.method = HTTP_METHOD_GET;
    cfg.cert_pem = RELAY_ROOT_CA_PEM;
    cfg.timeout_ms = HTTP_HEALTHZ_TIMEOUT_MS;
    cfg.buffer_size = 1024;
    cfg.buffer_size_tx = 512;

    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) return false;

    esp_err_t err = esp_http_client_open(client, 0);
    if (err != ESP_OK) {
        Serial.printf("[RELAY] GET /healthz open failed: %s\n", esp_err_to_name(err));
        esp_http_client_cleanup(client);
        return false;
    }

    int contentLen = esp_http_client_fetch_headers(client);
    int code = esp_http_client_get_status_code(client);
    String body = readBodyEspHttp(client, 2048);
    esp_http_client_close(client);
    esp_http_client_cleanup(client);

    if (code != 200) {
        Serial.printf("[RELAY] GET /healthz -> HTTP %d (len=%d)\n", code, contentLen);
        return false;
    }

    JsonDocument doc;
    if (deserializeJson(doc, body) != DeserializationError::Ok) {
        Serial.println("[RELAY] healthz JSON parse failed");
        return false;
    }
    bool ok = doc["ok"] | false;
    outVersion = doc["version"] | "unknown";
    outQueueDepth = doc["queue_depth"] | 0;
    return ok;
}

UploadResult RelayClient::uploadUtteranceWav(const String &requestId,
                                             const int16_t *pcmSamples,
                                             size_t sampleCount) {
    UploadResult res;
    res.requestId = requestId;

    if (!hasValidToken()) {
        res.errorMsg = "未設定裝置權杖";
        res.retryable = false;
        return res;
    }
    if (!pcmSamples || sampleCount == 0) {
        res.errorMsg = "空白錄音";
        res.retryable = false;
        return res;
    }

    uint32_t pcmBytes = (uint32_t)(sampleCount * sizeof(int16_t));
    uint32_t wavTotal = 44 + pcmBytes;
    if (wavTotal > AUDIO_MAX_UPLOAD_BYTES) {
        res.httpCode = 413;
        res.errorMsg = "錄音過長 (>5MB)";
        res.retryable = false;
        return res;
    }

    esp_http_client_config_t cfg = {};
    cfg.url = RELAY_BASE_URL "/pin/v1/utterances";
    cfg.method = HTTP_METHOD_POST;
    cfg.cert_pem = RELAY_ROOT_CA_PEM;
    cfg.timeout_ms = HTTP_UPLOAD_TIMEOUT_MS;
    cfg.buffer_size = 2048;
    cfg.buffer_size_tx = 2048;

    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) {
        res.errorMsg = "HTTP 初始化失敗";
        res.retryable = true;
        return res;
    }

    // Set headers (NEVER log Authorization header!)
    String authVal = String("Bearer ") + DEVICE_TOKEN_LOCAL_ONLY;
    esp_http_client_set_header(client, "Authorization", authVal.c_str());
    esp_http_client_set_header(client, "X-Request-Id", requestId.c_str());
    esp_http_client_set_header(client, "X-Device-Id", MUSE_DEVICE_ID);
    esp_http_client_set_header(client, "Content-Type", "audio/wav");

    Serial.printf("[RELAY] POST /pin/v1/utterances (req=%s, wav=%u KB)...\n",
                  requestId.c_str(), (unsigned)(wavTotal / 1024));

    uint32_t t0 = millis();
    esp_err_t err = esp_http_client_open(client, (int)wavTotal);
    if (err != ESP_OK) {
        Serial.printf("[RELAY] POST open failed: %s\n", esp_err_to_name(err));
        esp_http_client_cleanup(client);
        res.errorMsg = "無法連線 Relay (TLS)";
        res.retryable = true;
        return res;
    }

    // Write 44-byte WAV header
    uint8_t wavHdr[44];
    AudioCodec::buildWavHeader(wavHdr, pcmBytes);
    if (!writeAllEspHttp(client, wavHdr, 44)) {
        Serial.println("[RELAY] WAV header write failed");
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        res.errorMsg = "上傳標頭中斷";
        res.retryable = true;
        return res;
    }

    // Stream PCM payload in 2KB DRAM-staged chunks from PSRAM
    const uint8_t *raw = (const uint8_t *)pcmSamples;
    uint8_t dramChunk[2048];
    uint32_t sent = 0;
    while (sent < pcmBytes) {
        size_t chunk = min((uint32_t)sizeof(dramChunk), pcmBytes - sent);
        memcpy(dramChunk, raw + sent, chunk);
        if (!writeAllEspHttp(client, dramChunk, chunk)) {
            Serial.printf("[RELAY] Upload write failed at %u/%u B\n",
                          (unsigned)sent, (unsigned)pcmBytes);
            esp_http_client_close(client);
            esp_http_client_cleanup(client);
            res.errorMsg = "上傳語音中斷";
            res.retryable = true;
            return res;
        }
        sent += (uint32_t)chunk;
        vTaskDelay(1);
    }

    Serial.printf("[RELAY] Sent %u KB in %ums, waiting for STT...\n",
                  (unsigned)(wavTotal / 1024), (unsigned)(millis() - t0));

    int hdrLen = esp_http_client_fetch_headers(client);
    res.httpCode = esp_http_client_get_status_code(client);
    String body = readBodyEspHttp(client, 8192);
    esp_http_client_close(client);
    esp_http_client_cleanup(client);

    Serial.printf("[RELAY] POST /pin/v1/utterances -> HTTP %d (hdrLen=%d, total=%ums)\n",
                  res.httpCode, hdrLen, (unsigned)(millis() - t0));

    if (res.httpCode == 401) {
        res.errorMsg = "裝置驗證失敗 (401)";
        res.retryable = false;
        return res;
    }
    if (res.httpCode == 413) {
        res.errorMsg = "錄音檔過大 (413)";
        res.retryable = false;
        return res;
    }
    if (res.httpCode < 200 || res.httpCode >= 300) {
        res.errorMsg = (res.httpCode <= 0) ? "STT 回應逾時" : (String("伺服器錯誤 (") + res.httpCode + ")");
        res.retryable = true;
        return res;
    }

    JsonDocument doc;
    if (deserializeJson(doc, body) != DeserializationError::Ok) {
        Serial.printf("[RELAY] Bad JSON: %s\n", body.c_str());
        res.errorMsg = "回應格式錯誤";
        res.retryable = true;
        return res;
    }

    res.requestId  = doc["request_id"] | requestId;
    res.status     = doc["status"] | "error";
    res.transcript = doc["transcript"] | "";

    if (res.status == "error") {
        Serial.printf("[RELAY] Upload returned status=error, body=%s\n", body.c_str());
        res.errorMsg = "語音辨識失敗，請重試";
        res.retryable = true;
        return res;
    }

    Serial.printf("[RELAY] Upload OK: status=%s transcript='%s'\n",
                  res.status.c_str(), res.transcript.c_str());
    res.ok = true;
    return res;
}

PollResult RelayClient::pollRequest(const String &requestId, int waitSec) {
    PollResult res;
    if (!hasValidToken()) {
        res.errorMsg = "未設定裝置權杖";
        res.retryable = false;
        return res;
    }

    String url = String(RELAY_BASE_URL) + "/pin/v1/requests/" + requestId + "?wait=" + String(waitSec);
    esp_http_client_config_t cfg = {};
    cfg.url = url.c_str();
    cfg.method = HTTP_METHOD_GET;
    cfg.cert_pem = RELAY_ROOT_CA_PEM;
    cfg.timeout_ms = HTTP_POLL_TIMEOUT_MS;
    cfg.buffer_size = 4096;
    cfg.buffer_size_tx = 512;

    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) {
        res.errorMsg = "無法建立連線";
        res.retryable = true;
        return res;
    }

    String authVal = String("Bearer ") + DEVICE_TOKEN_LOCAL_ONLY;
    esp_http_client_set_header(client, "Authorization", authVal.c_str());

    esp_err_t err = esp_http_client_open(client, 0);
    if (err != ESP_OK) {
        Serial.printf("[RELAY] Poll open failed: %s\n", esp_err_to_name(err));
        esp_http_client_cleanup(client);
        res.errorMsg = "網路逾時或中斷";
        res.retryable = true;
        return res;
    }

    (void)esp_http_client_fetch_headers(client);
    res.httpCode = esp_http_client_get_status_code(client);
    String body = readBodyEspHttp(client, 16384);
    esp_http_client_close(client);
    esp_http_client_cleanup(client);

    if (res.httpCode == 401) {
        res.errorMsg = "裝置驗證失敗 (401)";
        res.retryable = false;
        return res;
    }
    if (res.httpCode != 200) {
        Serial.printf("[RELAY] Poll %s -> HTTP %d\n", requestId.c_str(), res.httpCode);
        res.errorMsg = (res.httpCode <= 0) ? "網路逾時或中斷" : (String("伺服器錯誤 (") + res.httpCode + ")");
        res.retryable = true;
        return res;
    }

    JsonDocument doc;
    if (deserializeJson(doc, body) != DeserializationError::Ok) {
        res.errorMsg = "回覆解析失敗";
        res.retryable = true;
        return res;
    }

    res.status    = doc["status"] | "thinking";
    res.replyText = doc["reply_text"] | "";
    if (!doc["tts_url"].isNull()) {
        res.ttsUrl = doc["tts_url"] | "";
    }
    res.ttsBytes  = doc["tts_bytes"] | 0;

    if (doc["pages"].is<JsonArray>()) {
        for (JsonVariant v : doc["pages"].as<JsonArray>()) {
            const char *s = v.as<const char *>();
            if (s && s[0]) res.pages.push_back(String(s));
        }
    }

    if (res.status == "error") {
        res.errorMsg = "Muse 處理失敗";
        res.retryable = true;
        return res;
    }

    Serial.printf("[RELAY] Poll status=%s reply_len=%d pages=%u tts='%s' (%u B)\n",
                  res.status.c_str(), res.replyText.length(), (unsigned)res.pages.size(),
                  res.ttsUrl.c_str(), (unsigned)res.ttsBytes);
    res.ok = true;
    return res;
}

bool RelayClient::downloadTtsMp3(const String &ttsUrl, uint8_t **outBuf, size_t &outLen, size_t maxBytes) {
    *outBuf = nullptr;
    outLen = 0;
    if (!hasValidToken() || ttsUrl.length() == 0) return false;

    String url = ttsUrl.startsWith("http") ? ttsUrl : (String(RELAY_BASE_URL) + ttsUrl);

    for (int attempt = 0; attempt < 3; ++attempt) {
        esp_http_client_config_t cfg = {};
        cfg.url = url.c_str();
        cfg.method = HTTP_METHOD_GET;
        cfg.cert_pem = RELAY_ROOT_CA_PEM;
        cfg.timeout_ms = 15000;
        cfg.buffer_size = 4096;
        cfg.buffer_size_tx = 512;

        esp_http_client_handle_t client = esp_http_client_init(&cfg);
        if (!client) return false;

        String authVal = String("Bearer ") + DEVICE_TOKEN_LOCAL_ONLY;
        esp_http_client_set_header(client, "Authorization", authVal.c_str());

        uint32_t t0 = millis();
        esp_err_t err = esp_http_client_open(client, 0);
        if (err != ESP_OK) {
            Serial.printf("[RELAY] TTS GET open failed: %s\n", esp_err_to_name(err));
            esp_http_client_cleanup(client);
            return false;
        }

        int contentLen = esp_http_client_fetch_headers(client);
        int code = esp_http_client_get_status_code(client);

        if (code == 404 && attempt < 2) {
            Serial.printf("[RELAY] TTS 404 (attempt %d/3, synthesizing...), retrying in 1.5s...\n", attempt + 1);
            esp_http_client_close(client);
            esp_http_client_cleanup(client);
            vTaskDelay(pdMS_TO_TICKS(1500));
            continue;
        }
        if (code != 200) {
            Serial.printf("[RELAY] TTS GET -> HTTP %d (len=%d)\n", code, contentLen);
            esp_http_client_close(client);
            esp_http_client_cleanup(client);
            return false;
        }

        size_t allocCap = (contentLen > 0 && (size_t)contentLen <= maxBytes) ? (size_t)contentLen : maxBytes;
        uint8_t *buf = (uint8_t *)heap_caps_malloc(allocCap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!buf) {
            Serial.println("[RELAY] TTS PSRAM alloc failed");
            esp_http_client_close(client);
            esp_http_client_cleanup(client);
            return false;
        }

        size_t totalRead = 0;
        uint8_t chunk[2048];
        while (totalRead < allocCap) {
            int want = (int)min((size_t)sizeof(chunk), allocCap - totalRead);
            int r = esp_http_client_read(client, (char *)chunk, want);
            if (r < 0) {
                Serial.printf("[RELAY] TTS read err=%d at %u B\n", r, (unsigned)totalRead);
                break;
            }
            if (r == 0) break;
            memcpy(buf + totalRead, chunk, (size_t)r);
            totalRead += (size_t)r;
        }

        esp_http_client_close(client);
        esp_http_client_cleanup(client);

        if (totalRead < 128) {
            heap_caps_free(buf);
            return false;
        }

        Serial.printf("[RELAY] TTS MP3 downloaded: %u B in %ums\n",
                      (unsigned)totalRead, (unsigned)(millis() - t0));
        *outBuf = buf;
        outLen = totalRead;
        return true;
    }
    return false;
}
