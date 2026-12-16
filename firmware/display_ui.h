#pragma once
#include <Arduino.h>
#include <vector>

enum class WifiUiDot {
    OFFLINE,
    CONNECTING,
    ONLINE_OK
};

class DisplayUi {
public:
    bool begin();
    void setBrightness(uint8_t percent); // 0..100
    void displayOff();
    void displayOn();

    // Load full Traditional Chinese MBF1 font from PSRAM (optional; Flash UI font is always fallback)
    void setExternalFont(const uint8_t *mbfData, size_t mbfLen);

    // V2: Full-screen dark-mode animation + glowing white status text + bottom-right battery (NO bar!)
    void renderAnimFrame(const uint8_t *jpgData, size_t jpgLen,
                         const char *statusText,
                         WifiUiDot wifiDot,
                         int batPercent, bool charging,
                         uint16_t audioRms = 0, bool showWaveform = false);

    // V2.1: Pure-black reply page with white TC text, bottom-center fox half-head,
    //       left "1/3" counter, right Facebook-blue button (▶▶ / ↩), and optional Mute button above it
    void renderReplyPage(const char *pageText, int pageIdx, int totalPages,
                         WifiUiDot wifiDot, int batPercent, bool charging,
                         bool showMuteBtn = false);

    // V2: Pure-black dark-mode error screen
    void renderErrorScreen(const uint8_t *avatarJpg, size_t avatarLen,
                           const char *errorTitle, const char *errorDetail,
                           bool allowRetry,
                           WifiUiDot wifiDot, int batPercent, bool charging);

    // Split arbitrary UTF-8 Traditional Chinese reply text into screen-sized pages
    std::vector<String> paginateText(const String &utf8Text, int maxWidthPx = 216, int maxLinesPerPage = 6);

private:
    uint16_t *_fb = nullptr; // 240x284 RGB565 backbuffer in PSRAM
    const uint8_t *_extFont = nullptr;
    size_t _extFontLen = 0;
    uint16_t _waveHistory[10] = {0};

    void flushToLcd();
    void fillRectFb(int x, int y, int w, int h, uint16_t color);
    void fillRectAlphaFb(int x, int y, int w, int h, uint16_t color, uint8_t alpha);
    void fillRoundRectAlphaFb(int x, int y, int w, int h, int r, uint16_t color, uint8_t alpha);
    void fillCircleAA(int cx, int cy, int r, uint16_t color);
    void drawHLineFb(int x, int y, int w, uint16_t color);
    void drawBatteryOverlay(int rightX, int y, int batPercent, bool charging);
    void drawWifiDot(int cx, int cy, WifiUiDot dot, int radius = 4);
    void drawFastForwardIcon(int cx, int cy, uint16_t color);
    void drawReturnIcon(int cx, int cy, uint16_t color);
    void drawMuteSpeakerIcon(int cx, int cy, uint16_t color, uint16_t bgCol);

    // MBF1 2-bit anti-aliased UTF-8 font helpers
    static uint32_t nextUtf8Codepoint(const char *&p);
    bool findGlyph(const uint8_t *fontData, size_t fontLen, uint32_t cp,
                   uint8_t &adv, uint8_t &w, uint8_t &h, int8_t &xOff, int8_t &yOff,
                   const uint8_t *&bitmapOut) const;
    bool lookupGlyph(uint32_t cp, uint8_t &adv, uint8_t &w, uint8_t &h,
                     int8_t &xOff, int8_t &yOff, const uint8_t *&bitmapOut) const;
    int  measureTextWidth(const char *utf8) const;
    int  drawTextUtf8(int x, int y, const char *utf8, uint16_t fgColor, uint16_t bgColor, int maxX = 236);
    int  drawTextUtf8Glow(int x, int y, const char *utf8, uint16_t fgColor, int maxX = 236, bool withScrim = true);
    static uint16_t blendRgb565(uint16_t fg, uint16_t bg, uint8_t alpha2Bit);
    static uint16_t blendRgb565Alpha(uint16_t fg, uint16_t bg, uint8_t alpha);

    // JPEGDEC callback bridge
    static DisplayUi *s_activeUi;
    bool decodeJpegToFb(const uint8_t *jpgData, size_t jpgLen, int xOffset = 0, int yOffset = 0, int maxHeight = 284);
};

extern DisplayUi displayUi;
