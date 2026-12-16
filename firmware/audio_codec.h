#pragma once
#include <Arduino.h>
#include <stdint.h>
#include <stddef.h>

enum class ChimeType {
    WAKE,
    LISTEN_START,
    LISTEN_STOP,
    REPLY_READY,
    ERROR_TONE
};

class AudioCodec {
public:
    bool begin();
    void end();

    // Speaker playback (Phase 1 chimes + V2.1 MP3 TTS playback)
    void playChime(ChimeType type);
    void playPcmMono16k(const int16_t *samples, size_t sampleCount);
    bool startTtsMp3(uint8_t *mp3Buf, size_t mp3Len); // Takes ownership of PSRAM mp3Buf
    void stopTts();
    bool isTtsPlaying() const { return _ttsPlaying; }
    void setSpeakerEnabled(bool enable);

    // Recording (16kHz mono 16-bit PCM into PSRAM buffer)
    bool startRecording();
    // Call repeatedly in loop/task; returns false when auto-stopped (silence/max/error)
    bool pollRecording(uint32_t &outElapsedMs, uint16_t &outRmsLevel, bool &outAutoStopped);
    void stopRecording();

    const int16_t *getRecordedPcm() const { return _pcmBuf; }
    int16_t       *getRecordedPcmMutable() { return _pcmBuf; }
    void           setRecordedSamples(size_t n) { _recordedSamples = min(n, _maxSamples); }
    size_t         getMaxSamples() const { return _maxSamples; }
    size_t         getRecordedSamples() const { return _recordedSamples; }
    size_t         getRecordedBytes() const { return _recordedSamples * sizeof(int16_t); }
    uint32_t       getRecordedDurationMs() const;
    bool           isRecording() const { return _recording; }
    bool           hasSpeechDetected() const { return _speechDetected; }

    // Write 44-byte RIFF WAV header for 16kHz mono 16-bit PCM
    static void buildWavHeader(uint8_t out44[44], uint32_t pcmBytes);

    bool isEs8311Ok() const { return _es8311Ok; }
    bool isEs7210Ok() const { return _es7210Ok; }
    void runMicDiag(uint32_t durationMs = 2000);

private:
    bool _initialized = false;
    bool _es8311Ok    = false;
    bool _es7210Ok    = false;
    volatile bool _recording   = false;
    volatile bool _autoStopped = false;
    volatile uint16_t _liveRms = 0;
    TaskHandle_t _recTaskHandle = nullptr;

    // Background MP3 TTS playback state
    volatile bool _ttsPlaying       = false;
    volatile bool _ttsStopRequested = false;
    TaskHandle_t  _ttsTaskHandle    = nullptr;
    uint8_t      *_ttsMp3Buf        = nullptr;
    size_t        _ttsMp3Len        = 0;
    static void ttsTaskEntry(void *arg);
    void ttsTaskLoop();

    int16_t *_pcmBuf         = nullptr; // PSRAM buffer: 45s * 16000 = 720,000 samples (1.44 MB)
    size_t   _maxSamples     = 0;
    volatile size_t _recordedSamples = 0;

    uint32_t _recStartMs     = 0;
    uint32_t _lastSpeechMs   = 0;
    volatile bool _speechDetected = false;
    uint16_t _speechStreak   = 0;
    uint32_t _noiseSum       = 0;
    uint16_t _noiseCount     = 0;
    uint16_t _noiseFloor     = 200;
    uint32_t _lastRmsLogMs   = 0;
    uint64_t _totalSumSq     = 0;
    uint16_t _maxRms         = 0;
    int16_t  _maxPeak        = 0;
    float    _dcPrevIn       = 0.0f;
    float    _dcPrevOut      = 0.0f;

    static void recTaskEntry(void *arg);
    void recTaskLoop();

    bool i2cWrite(uint8_t addr, uint8_t reg, uint8_t val);
    bool i2cRead(uint8_t addr, uint8_t reg, uint8_t &val);
    bool initI2s();
    bool initEs8311();
    bool initEs7210();
    void setEs7210Active(bool active);
    void setEs8311Mute(bool mute);
    void writeSilenceMs(uint16_t ms);
    void playBellNote(float freqHz, uint16_t durationMs, float amplitude, float decayRate);
};

extern AudioCodec audio;
