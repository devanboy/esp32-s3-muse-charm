#include "anim_player.h"
#include "board_config.h"
#include "config.h"
#include "flash_assets.h"
#include "audio_codec.h"

#include <FS.h>
#include <SD_MMC.h>
#include <SD.h>
#include <SPI.h>
#include <esp_heap_caps.h>

AnimPlayer animPlayer;

static SPIClass s_sdSpi(FSPI);

static const char *ANIM_NAMES[(int)AnimId::COUNT] = {
    "waking", "idle", "working", "making", "celebrate"
};

static fs::FS &getSdFs(bool useMmc) {
    if (useMmc) return SD_MMC;
    return SD;
}

bool AnimPlayer::mountSd() {
    if (_sdMounted) return true;

    // Method 1: Official Waveshare BSP uses SDMMC 1-bit on CLK=2, CMD=1, D0=3
    SD_MMC.setPins(PIN_SD_CLK_SCK, PIN_SD_CMD_MOSI, PIN_SD_D0_MISO);
    if (SD_MMC.begin("/sdcard", true /* 1-bit mode */, false /* no auto format */, SDMMC_FREQ_DEFAULT)) {
        if (SD_MMC.cardType() != CARD_NONE) {
            _useSdMmc = true;
            _sdMounted = true;
            Serial.printf("[SD] Mounted via SDMMC 1-bit! Size=%llu MB\n",
                          SD_MMC.cardSize() / (1024ULL * 1024ULL));
            return true;
        }
        SD_MMC.end();
    }

    // Method 2: SPI fallback on SCK=2, MISO=3, MOSI=1, CS=42
    s_sdSpi.begin(PIN_SD_CLK_SCK, PIN_SD_D0_MISO, PIN_SD_CMD_MOSI, PIN_SD_CS);
    if (SD.begin(PIN_SD_CS, s_sdSpi, 20000000)) {
        if (SD.cardType() != CARD_NONE) {
            _useSdMmc = false;
            _sdMounted = true;
            Serial.printf("[SD] Mounted via SPI fallback! Size=%llu MB\n",
                          SD.cardSize() / (1024ULL * 1024ULL));
            return true;
        }
        SD.end();
    }

    Serial.println("[SD] Mount failed (no card or exFAT/unformatted — requires FAT32)");
    return false;
}

void AnimPlayer::unmountSd() {
    if (!_sdMounted) return;
    if (_useSdMmc) {
        SD_MMC.end();
    } else {
        SD.end();
        s_sdSpi.end();
    }
    _sdMounted = false;
    Serial.println("[SD] Unmounted cleanly for low power");
}

bool AnimPlayer::loadAnimBank(AnimId id, const char *folderName) {
    fs::FS &fs = getSdFs(_useSdMmc);
    AnimBank &bank = _banks[(int)id];
    if (bank.blob) return true;

    // Pass 1: measure total bytes for all existing frames
    size_t totalBytes = 0;
    int count = 0;
    uint32_t sizes[MAX_FRAMES] = {0};
    char path[64];

    for (int i = 1; i <= MAX_FRAMES; ++i) {
        snprintf(path, sizeof(path), "%s/%s/frame_%03d.jpg", SD_ANIM_ROOT, folderName, i);
        File f = fs.open(path, FILE_READ);
        if (!f) break;
        sizes[count] = (uint32_t)f.size();
        totalBytes += sizes[count];
        f.close();
        count++;
    }

    if (count == 0 || totalBytes == 0) {
        Serial.printf("[ANIM] Missing %s/%s frames on SD\n", SD_ANIM_ROOT, folderName);
        return false;
    }

    bank.blob = (uint8_t *)heap_caps_malloc(totalBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!bank.blob) {
        Serial.printf("[ANIM] PSRAM alloc failed for %s (%u B)\n", folderName, (unsigned)totalBytes);
        return false;
    }

    // Pass 2: read all frames into contiguous PSRAM buffer
    uint32_t off = 0;
    for (int i = 0; i < count; ++i) {
        snprintf(path, sizeof(path), "%s/%s/frame_%03d.jpg", SD_ANIM_ROOT, folderName, i + 1);
        File f = fs.open(path, FILE_READ);
        if (!f) {
            bank.lengths[i] = 0;
            continue;
        }
        size_t got = f.read(bank.blob + off, sizes[i]);
        f.close();
        bank.offsets[i] = off;
        bank.lengths[i] = (uint32_t)got;
        off += (uint32_t)got;
    }
    bank.frameCount = count;
    Serial.printf("[ANIM] Loaded %-9s: %d frames (%u KB in PSRAM)\n",
                  folderName, count, (unsigned)(off / 1024));
    return true;
}

bool AnimPlayer::loadFontFromSd() {
    fs::FS &fs = getSdFs(_useSdMmc);
    File f = fs.open(SD_FONT_PATH, FILE_READ);
    if (!f) {
        Serial.printf("[FONT] %s not found on SD (using Flash UI font)\n", SD_FONT_PATH);
        return false;
    }
    size_t sz = f.size();
    _fontBuf = (uint8_t *)heap_caps_malloc(sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!_fontBuf) {
        Serial.printf("[FONT] PSRAM alloc failed for font (%u KB)\n", (unsigned)(sz / 1024));
        f.close();
        return false;
    }
    size_t got = f.read(_fontBuf, sz);
    f.close();
    if (got != sz) {
        heap_caps_free(_fontBuf);
        _fontBuf = nullptr;
        return false;
    }
    _fontLen = sz;
    Serial.printf("[FONT] Loaded %s (%u KB in PSRAM)\n", SD_FONT_PATH, (unsigned)(sz / 1024));
    return true;
}

bool AnimPlayer::preloadAssetsFromSd() {
    uint32_t t0 = millis();
    if (!mountSd()) {
        _sdLoaded = false;
        return false;
    }

    loadFontFromSd();

    int loadedBanks = 0;
    for (int i = 0; i < (int)AnimId::COUNT; ++i) {
        if (loadAnimBank((AnimId)i, ANIM_NAMES[i])) {
            loadedBanks++;
        }
    }

    // Check once during preload whether offline WAV queue has pending items
    {
        fs::FS &fs = getSdFs(_useSdMmc);
        File dir = fs.open(SD_QUEUE_DIR);
        _offlineQueueCached = false;
        if (dir && dir.isDirectory()) {
            File entry = dir.openNextFile();
            while (entry) {
                String nm = entry.name();
                if (!entry.isDirectory() && nm.endsWith(".wav")) {
                    _offlineQueueCached = true;
                    entry.close();
                    break;
                }
                entry.close();
                entry = dir.openNextFile();
            }
            dir.close();
        }
    }

    unmountSd(); // Immediately unmount after preloading to save power!

    _sdLoaded = (loadedBanks > 0);
    Serial.printf("[ANIM] Preload done in %ums (%d/%d banks, free PSRAM=%u KB)\n",
                  (unsigned)(millis() - t0), loadedBanks, (int)AnimId::COUNT,
                  (unsigned)(ESP.getFreePsram() / 1024));
    return _sdLoaded;
}

void AnimPlayer::setAnimation(AnimId id, bool loop) {
    if (_curAnim == id && _loop == loop && !_finished) return;
    _curAnim = id;
    _loop = loop;
    _finished = false;
    _curFrame = 0;
    _lastFrameMs = 0; // Force immediate frame draw
}

FrameSlice AnimPlayer::getCurrentFrame(bool &outFrameChanged) {
    outFrameChanged = false;
    const AnimBank &bank = _banks[(int)_curAnim];
    if (!bank.blob || bank.frameCount == 0) {
        // Graceful Flash fallback when SD card is missing/unformatted
        if (_lastFrameMs == 0) {
            _lastFrameMs = millis();
            outFrameChanged = true;
        }
        return { WAKING_FIRST_JPG, WAKING_FIRST_JPG_LEN };
    }

    uint32_t now = millis();
    if (_lastFrameMs == 0) {
        _lastFrameMs = now;
        _curFrame = 0;
        outFrameChanged = true;
    } else if (!_finished && (now - _lastFrameMs >= ANIM_FRAME_INTERVAL_MS)) {
        uint32_t steps = (now - _lastFrameMs) / ANIM_FRAME_INTERVAL_MS;
        _lastFrameMs += steps * ANIM_FRAME_INTERVAL_MS;
        _curFrame += (int)steps;
        if (_curFrame >= bank.frameCount) {
            if (_loop) {
                _curFrame %= bank.frameCount;
            } else {
                _curFrame = bank.frameCount - 1;
                _finished = true;
            }
        }
        outFrameChanged = true;
    }

    return { bank.blob + bank.offsets[_curFrame], bank.lengths[_curFrame] };
}

bool AnimPlayer::saveOfflineWav(const char *uuid, const int16_t *pcm, size_t samples) {
    if (!uuid || !pcm || samples == 0) return false;
    if (!mountSd()) return false;

    fs::FS &fs = getSdFs(_useSdMmc);
    if (!fs.exists("/muse")) fs.mkdir("/muse");
    if (!fs.exists(SD_QUEUE_DIR)) fs.mkdir(SD_QUEUE_DIR);

    char path[96];
    snprintf(path, sizeof(path), "%s/%s.wav", SD_QUEUE_DIR, uuid);
    File f = fs.open(path, FILE_WRITE);
    if (!f) {
        unmountSd();
        return false;
    }

    uint32_t pcmBytes = (uint32_t)(samples * sizeof(int16_t));
    uint8_t hdr[44];
    AudioCodec::buildWavHeader(hdr, pcmBytes);
    f.write(hdr, 44);

    const uint8_t *raw = (const uint8_t *)pcm;
    size_t written = 0;
    while (written < pcmBytes) {
        size_t chunk = min((size_t)4096, (size_t)(pcmBytes - written));
        size_t w = f.write(raw + written, chunk);
        if (w == 0) break;
        written += w;
    }
    f.close();
    unmountSd();
    if (written == pcmBytes) _offlineQueueCached = true;
    Serial.printf("[SD] Saved offline WAV %s (%u KB)\n", path, (unsigned)((written + 44) / 1024));
    return written == pcmBytes;
}

bool AnimPlayer::hasOfflineQueue() {
    return _offlineQueueCached;
}

bool AnimPlayer::popOfflineWav(String &outUuid, int16_t *pcmDst, size_t maxSamples, size_t &outSamples) {
    outSamples = 0;
    if (!pcmDst || maxSamples == 0) return false;
    if (!mountSd()) return false;

    fs::FS &fs = getSdFs(_useSdMmc);
    File dir = fs.open(SD_QUEUE_DIR);
    String targetPath;
    if (dir && dir.isDirectory()) {
        File entry = dir.openNextFile();
        while (entry) {
            String nm = entry.name();
            if (!entry.isDirectory() && nm.endsWith(".wav")) {
                int slash = nm.lastIndexOf('/');
                String base = (slash >= 0) ? nm.substring(slash + 1) : nm;
                outUuid = base.substring(0, base.length() - 4);
                targetPath = String(SD_QUEUE_DIR) + "/" + base;
                entry.close();
                break;
            }
            entry.close();
            entry = dir.openNextFile();
        }
        dir.close();
    }

    if (targetPath.isEmpty()) {
        _offlineQueueCached = false;
        unmountSd();
        return false;
    }

    File f = fs.open(targetPath, FILE_READ);
    if (!f || f.size() <= 44) {
        if (f) f.close();
        fs.remove(targetPath);
        unmountSd();
        return false;
    }

    f.seek(44);
    size_t availBytes = f.size() - 44;
    size_t maxBytes = maxSamples * sizeof(int16_t);
    size_t toRead = min(availBytes, maxBytes);
    size_t got = f.read((uint8_t *)pcmDst, toRead);
    f.close();
    fs.remove(targetPath);
    unmountSd();

    outSamples = got / sizeof(int16_t);
    Serial.printf("[SD] Popped offline WAV %s (%u samples)\n", outUuid.c_str(), (unsigned)outSamples);
    return outSamples > 0;
}
