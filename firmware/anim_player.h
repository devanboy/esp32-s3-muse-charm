#pragma once
#include <Arduino.h>
#include <stdint.h>
#include <stddef.h>

enum class AnimId : uint8_t {
    WAKING = 0,
    IDLE = 1,
    WORKING = 2,
    MAKING = 3,
    CELEBRATE = 4,
    COUNT = 5
};

struct FrameSlice {
    const uint8_t *data = nullptr;
    size_t         len  = 0;
};

class AnimPlayer {
public:
    // Mount microSD, preload all 5 animations + full TC font into PSRAM, then unmount SD!
    bool preloadAssetsFromSd();

    // Playback state control
    void setAnimation(AnimId id, bool loop = true);
    AnimId getAnimation() const { return _curAnim; }
    bool isFinished() const { return _finished; }

    // Advance frame according to 12fps clock and return current JPEG slice (always valid: falls back to Flash)
    FrameSlice getCurrentFrame(bool &outFrameChanged);

    bool isSdLoaded() const { return _sdLoaded; }
    const uint8_t *getFontData() const { return _fontBuf; }
    size_t         getFontLen() const { return _fontLen; }

    // Offline WAV queue helpers on microSD (mount -> read/write -> unmount cleanly)
    bool saveOfflineWav(const char *uuid, const int16_t *pcm, size_t samples);
    bool popOfflineWav(String &outUuid, int16_t *pcmDst, size_t maxSamples, size_t &outSamples);
    bool hasOfflineQueue();

    void unmountSd();

private:
    static constexpr int MAX_FRAMES = 60;
    struct AnimBank {
        uint8_t *blob = nullptr; // Single contiguous PSRAM block holding all JPEGs for this state
        uint32_t offsets[MAX_FRAMES] = {0};
        uint32_t lengths[MAX_FRAMES] = {0};
        int      frameCount = 0;
    };

    AnimBank _banks[(int)AnimId::COUNT];
    uint8_t *_fontBuf = nullptr;
    size_t   _fontLen = 0;

    bool     _sdLoaded = false;
    bool     _useSdMmc = false;
    bool     _sdMounted = false;
    bool     _offlineQueueCached = false;

    AnimId   _curAnim = AnimId::WAKING;
    bool     _loop = false;
    bool     _finished = false;
    int      _curFrame = 0;
    uint32_t _lastFrameMs = 0;

    bool mountSd();
    bool loadAnimBank(AnimId id, const char *folderName);
    bool loadFontFromSd();
};

extern AnimPlayer animPlayer;
