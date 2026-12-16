#pragma once
#include <Arduino.h>
#include <vector>

struct UploadResult {
    bool   ok         = false;
    int    httpCode   = 0;
    String requestId;
    String status;      // "done" | "queued" | "error"
    String transcript;
    String errorMsg;
    bool   retryable  = false;
};

struct PollResult {
    bool   ok         = false;
    int    httpCode   = 0;
    String status;      // "thinking" | "done" | "error"
    String replyText;
    std::vector<String> pages;
    String ttsUrl;      // Relative path e.g. "/pin/v1/requests/<rid>/tts.mp3" (empty if unavailable)
    size_t ttsBytes   = 0;
    String errorMsg;
    bool   retryable  = false;
};

class RelayClient {
public:
    // Generate RFC4122-like random UUID v4 using ESP32 hardware RNG
    static String generateUuidV4();

    // GET /healthz (root path, verified TLS with ISRG Root X1+X2, no token sent)
    bool checkHealthz(String &outVersion, int &outQueueDepth);

    // POST /pin/v1/utterances (streamed WAV from PSRAM over verified TLS)
    // Idempotent via requestId: retries MUST pass the same requestId!
    UploadResult uploadUtteranceWav(const String &requestId,
                                    const int16_t *pcmSamples,
                                    size_t sampleCount);

    // GET /pin/v1/requests/{request_id}?wait=25 (verified TLS long-poll)
    PollResult pollRequest(const String &requestId, int waitSec = 25);

    // GET /pin/v1/requests/{request_id}/tts.mp3 (verified TLS, downloads into PSRAM buffer)
    // Caller owns *outBuf (allocated with heap_caps_malloc PSRAM) when returning true.
    bool downloadTtsMp3(const String &ttsUrl, uint8_t **outBuf, size_t &outLen, size_t maxBytes = 524288);

private:
    bool hasValidToken() const;
};

extern RelayClient relayClient;
