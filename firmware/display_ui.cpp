#include "display_ui.h"
#include "board_config.h"
#include "config.h"
#include "flash_assets.h"

#include <Arduino_GFX_Library.h>
#include <JPEGDEC.h>
#include <esp_heap_caps.h>
#include <math.h>

DisplayUi displayUi;
DisplayUi *DisplayUi::s_activeUi = nullptr;

static Arduino_DataBus *s_bus = nullptr;
static Arduino_ST7789  *s_gfx = nullptr;
static JPEGDEC          s_jpeg;
static int              s_jpegXOff = 0;
static int              s_jpegYOff = 0;
static int              s_jpegMaxH = LCD_HEIGHT;

// V2 Pure-Black Muse Charm Color Palette (RGB565)
static constexpr uint16_t COL_WHITE      = 0xFFFF;
static constexpr uint16_t COL_BLACK      = 0x0000;
static constexpr uint16_t COL_GLOW_ICE   = 0xDFBF; // Soft cool-white glow halo
static constexpr uint16_t COL_SCRIM_DARK = 0x10A2; // Soft translucent charcoal (#101414)
static constexpr uint16_t COL_PILL_GRAY  = 0x31A6; // Translucent pill (#303434)
static constexpr uint16_t COL_TEXT_MUTED = 0x9CF3; // Light neutral gray
static constexpr uint16_t COL_FB_BLUE    = 0x1BBF; // Facebook Blue (#1877F2)
static constexpr uint16_t COL_ACCENT     = 0xFC60; // Fox orange (#FF8C00)
static constexpr uint16_t COL_GREEN      = 0x2E8B;
static constexpr uint16_t COL_AMBER      = 0xFD20;
static constexpr uint16_t COL_RED        = 0xE8E4;
static constexpr uint16_t COL_BTN_RETRY  = 0x1BBF;
static constexpr uint16_t COL_BTN_BACK   = 0x3186;

bool DisplayUi::begin() {
    pinMode(PIN_LCD_BL, OUTPUT);
    digitalWrite(PIN_LCD_BL, LOW);

    // Allocate full 240x284 RGB565 framebuffer in PSRAM (136 KB)
    _fb = (uint16_t *)heap_caps_malloc(LCD_WIDTH * LCD_HEIGHT * sizeof(uint16_t),
                                       MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!_fb) {
        Serial.println("[UI] PSRAM framebuffer alloc failed!");
        return false;
    }
    fillRectFb(0, 0, LCD_WIDTH, LCD_HEIGHT, COL_BLACK);

    s_bus = new Arduino_ESP32SPI(PIN_LCD_DC, PIN_LCD_CS, PIN_LCD_SCK, PIN_LCD_MOSI, GFX_NOT_DEFINED);
    s_gfx = new Arduino_ST7789(s_bus, PIN_LCD_RST, 0 /* rotation */, true /* IPS */,
                               LCD_WIDTH, LCD_HEIGHT, 0, 0, 0, 0);
    if (!s_gfx->begin(LCD_SPI_HZ)) {
        Serial.println("[UI] ST7789 begin failed!");
        return false;
    }
    s_gfx->fillScreen(COL_BLACK);

    ledcAttach(PIN_LCD_BL, 5000, 8);
    setBrightness(LCD_BRIGHTNESS_ACTIVE);

    Serial.println("[UI] ST7789P 240x284 V2 Dark Mode + PSRAM backbuffer ready");
    return true;
}

void DisplayUi::setBrightness(uint8_t percent) {
    if (percent > 100) percent = 100;
    uint32_t duty = (255U * percent) / 100U;
    ledcWrite(PIN_LCD_BL, duty);
}

void DisplayUi::displayOff() {
    setBrightness(0);
    if (s_gfx) {
        s_gfx->displayOff();
    }
    if (s_bus) {
        s_bus->sendCommand(0x10); // ST7789 SLPIN (Sleep In) for minimum LCD booster current
    }
    delay(5);
}

void DisplayUi::displayOn() {
    if (s_bus) {
        s_bus->sendCommand(0x11); // ST7789 SLPOUT (Sleep Out)
        delay(120);
    }
    if (s_gfx) s_gfx->displayOn();
    setBrightness(LCD_BRIGHTNESS_ACTIVE);
}

void DisplayUi::setExternalFont(const uint8_t *mbfData, size_t mbfLen) {
    if (mbfData && mbfLen >= 16 && memcmp(mbfData, "MBF1", 4) == 0) {
        _extFont = mbfData;
        _extFontLen = mbfLen;
        uint32_t count = 0;
        memcpy(&count, mbfData + 8, 4);
        Serial.printf("[UI] External TC font active (%u glyphs, %u KB)\n",
                      (unsigned)count, (unsigned)(mbfLen / 1024));
    }
}

void DisplayUi::flushToLcd() {
    if (!s_gfx || !_fb) return;
    s_gfx->draw16bitRGBBitmap(0, 0, _fb, LCD_WIDTH, LCD_HEIGHT);
}

uint16_t DisplayUi::blendRgb565(uint16_t fg, uint16_t bg, uint8_t q) {
    if (q == 0) return bg;
    if (q == 3) return fg;
    uint32_t fr = (fg >> 11) & 0x1F, fgn = (fg >> 5) & 0x3F, fb = fg & 0x1F;
    uint32_t br = (bg >> 11) & 0x1F, bgn = (bg >> 5) & 0x3F, bb = bg & 0x1F;
    uint32_t r = (fr * q + br * (3 - q)) / 3;
    uint32_t g = (fgn * q + bgn * (3 - q)) / 3;
    uint32_t b = (fb * q + bb * (3 - q)) / 3;
    return (uint16_t)((r << 11) | (g << 5) | b);
}

uint16_t DisplayUi::blendRgb565Alpha(uint16_t fg, uint16_t bg, uint8_t alpha) {
    if (alpha == 0) return bg;
    if (alpha == 255) return fg;
    uint32_t inv = 255 - alpha;
    uint32_t fr = (fg >> 11) & 0x1F, fgn = (fg >> 5) & 0x3F, fb = fg & 0x1F;
    uint32_t br = (bg >> 11) & 0x1F, bgn = (bg >> 5) & 0x3F, bb = bg & 0x1F;
    uint32_t r = (fr * alpha + br * inv + 127) / 255;
    uint32_t g = (fgn * alpha + bgn * inv + 127) / 255;
    uint32_t b = (fb * alpha + bb * inv + 127) / 255;
    return (uint16_t)((r << 11) | (g << 5) | b);
}

void DisplayUi::fillRectFb(int x, int y, int w, int h, uint16_t color) {
    if (!_fb) return;
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > LCD_WIDTH)  w = LCD_WIDTH - x;
    if (y + h > LCD_HEIGHT) h = LCD_HEIGHT - y;
    if (w <= 0 || h <= 0) return;

    for (int row = y; row < y + h; ++row) {
        uint16_t *dst = _fb + row * LCD_WIDTH + x;
        for (int col = 0; col < w; ++col) {
            dst[col] = color;
        }
    }
}

void DisplayUi::fillRectAlphaFb(int x, int y, int w, int h, uint16_t color, uint8_t alpha) {
    if (!_fb || alpha == 0) return;
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > LCD_WIDTH)  w = LCD_WIDTH - x;
    if (y + h > LCD_HEIGHT) h = LCD_HEIGHT - y;
    if (w <= 0 || h <= 0) return;

    for (int row = y; row < y + h; ++row) {
        uint16_t *dst = _fb + row * LCD_WIDTH + x;
        for (int col = 0; col < w; ++col) {
            dst[col] = blendRgb565Alpha(color, dst[col], alpha);
        }
    }
}

void DisplayUi::fillRoundRectAlphaFb(int x, int y, int w, int h, int r, uint16_t color, uint8_t alpha) {
    if (!_fb || w <= 0 || h <= 0 || alpha == 0) return;
    if (r > w / 2) r = w / 2;
    if (r > h / 2) r = h / 2;

    int x0 = max(0, x), y0 = max(0, y);
    int x1 = min(LCD_WIDTH, x + w), y1 = min(LCD_HEIGHT, y + h);
    float rf = (float)r;

    for (int py = y0; py < y1; ++py) {
        uint16_t *dst = _fb + py * LCD_WIDTH;
        int dy = 0;
        if (py < y + r) dy = (y + r) - py;
        else if (py >= y + h - r) dy = py - (y + h - r - 1);

        for (int px = x0; px < x1; ++px) {
            int dx = 0;
            if (px < x + r) dx = (x + r) - px;
            else if (px >= x + w - r) dx = px - (x + w - r - 1);

            if (dx == 0 || dy == 0) {
                dst[px] = blendRgb565Alpha(color, dst[px], alpha);
            } else {
                float dist = sqrtf((float)(dx * dx + dy * dy));
                if (dist <= rf - 0.5f) {
                    dst[px] = blendRgb565Alpha(color, dst[px], alpha);
                } else if (dist < rf + 0.5f) {
                    uint8_t a = (uint8_t)(alpha * (rf + 0.5f - dist));
                    dst[px] = blendRgb565Alpha(color, dst[px], a);
                }
            }
        }
    }
}

void DisplayUi::fillCircleAA(int cx, int cy, int r, uint16_t color) {
    if (!_fb || r <= 0) return;
    int x0 = max(0, cx - r - 1), x1 = min(LCD_WIDTH - 1, cx + r + 1);
    int y0 = max(0, cy - r - 1), y1 = min(LCD_HEIGHT - 1, cy + r + 1);
    float rf = (float)r;

    for (int py = y0; py <= y1; ++py) {
        uint16_t *row = _fb + py * LCD_WIDTH;
        float dy = (float)(py - cy);
        for (int px = x0; px <= x1; ++px) {
            float dx = (float)(px - cx);
            float d = sqrtf(dx * dx + dy * dy);
            if (d <= rf - 0.5f) {
                row[px] = color;
            } else if (d < rf + 0.5f) {
                uint8_t a = (uint8_t)(255.0f * (rf + 0.5f - d));
                row[px] = blendRgb565Alpha(color, row[px], a);
            }
        }
    }
}

void DisplayUi::drawHLineFb(int x, int y, int w, uint16_t color) {
    fillRectFb(x, y, w, 1, color);
}

void DisplayUi::drawWifiDot(int cx, int cy, WifiUiDot dot, int radius) {
    uint16_t col = COL_RED;
    if (dot == WifiUiDot::ONLINE_OK) col = COL_GREEN;
    else if (dot == WifiUiDot::CONNECTING) col = COL_AMBER;

    // Subtle soft glow ring around the dot
    int gr = radius + 2;
    for (int dy = -gr; dy <= gr; ++dy) {
        for (int dx = -gr; dx <= gr; ++dx) {
            int px = cx + dx, py = cy + dy;
            if (px < 0 || px >= LCD_WIDTH || py < 0 || py >= LCD_HEIGHT) continue;
            float d = sqrtf((float)(dx * dx + dy * dy));
            if (d <= (float)radius) {
                _fb[py * LCD_WIDTH + px] = col;
            } else if (d < (float)gr) {
                uint8_t a = (uint8_t)(90.0f * (1.0f - (d - radius) / 2.0f));
                _fb[py * LCD_WIDTH + px] = blendRgb565Alpha(col, _fb[py * LCD_WIDTH + px], a);
            }
        }
    }
}

void DisplayUi::drawBatteryOverlay(int rightX, int y, int batPercent, bool charging) {
    if (batPercent < 0) return;

    // Authentic iOS / iPhone Retina-smooth SDF anti-aliased battery icon (27x13 capsule + detached curved cap)
    // Colors: iOS Green #34C759 (0x362B), iOS Yellow #FFCC00 (0xFE60), iOS Red #FF3B30 (0xF9E6), iOS Silver #C8CCD2 (0xCE7A)
    static constexpr uint16_t COL_IOS_GREEN  = 0x362B;
    static constexpr uint16_t COL_IOS_YELLOW = 0xFE60;
    static constexpr uint16_t COL_IOS_RED    = 0xF9E6;
    static constexpr uint16_t COL_IOS_BORDER = 0xCE7A;

    const float bx = (float)(rightX - 30);
    const float by = (float)y;
    const float bw = 27.0f;
    const float bh = 13.0f;
    const float cx = bx + bw * 0.5f;
    const float cy = by + bh * 0.5f;
    const float rOut = 3.6f;

    auto roundedBoxSdf = [](float px, float py, float halfW, float halfH, float r) -> float {
        float qx = fabsf(px) - (halfW - r);
        float qy = fabsf(py) - (halfH - r);
        float mx = (qx > 0.0f) ? qx : 0.0f;
        float my = (qy > 0.0f) ? qy : 0.0f;
        float outside = sqrtf(mx * mx + my * my);
        float inside = (qx > qy) ? qx : qy;
        if (inside > 0.0f) inside = 0.0f;
        return outside + inside - r;
    };

    uint16_t fillCol = COL_IOS_GREEN;
    if (!charging) {
        if (batPercent <= 20) fillCol = COL_IOS_RED;
        else if (batPercent <= 30) fillCol = COL_IOS_YELLOW;
    }

    // Inner fill capsule metrics (2.2px inset all around)
    const float inPad = 2.2f;
    const float inMaxW = bw - inPad * 2.0f;
    const float inH = bh - inPad * 2.0f;
    float fillW = inMaxW * (float)constrain(batPercent, 0, 100) / 100.0f;
    if (batPercent > 0 && fillW < 3.6f) fillW = 3.6f;
    const float fillCx = bx + inPad + fillW * 0.5f;
    const float fillR  = (fillW < 4.4f) ? (fillW * 0.42f) : 1.9f;

    int x0 = max(0, (int)floorf(bx - 1.5f));
    int x1 = min(LCD_WIDTH - 1, (int)ceilf(bx + bw + 4.5f));
    int y0 = max(0, (int)floorf(by - 1.5f));
    int y1 = min(LCD_HEIGHT - 1, (int)ceilf(by + bh + 1.5f));

    for (int pyi = y0; pyi <= y1; ++pyi) {
        float py = (float)pyi + 0.5f;
        uint16_t *row = _fb + pyi * LCD_WIDTH;
        for (int pxi = x0; pxi <= x1; ++pxi) {
            float px = (float)pxi + 0.5f;

            // 1. Main capsule interior (soft dark Apple glass) + smooth 1.3px silver border
            float dOut = roundedBoxSdf(px - cx, py - cy, bw * 0.5f, bh * 0.5f, rOut);
            if (dOut < 0.8f) {
                // Dark translucent interior for effortless legibility on any background
                float bodyCov = constrain(0.5f - dOut, 0.0f, 1.0f);
                if (bodyCov > 0.0f) {
                    row[pxi] = blendRgb565Alpha(COL_BLACK, row[pxi], (uint8_t)(125.0f * bodyCov));
                }
                // Anti-aliased outer ring (-1.35 .. 0.0)
                float outerEdge = constrain(0.5f - dOut, 0.0f, 1.0f);
                float innerEdge = constrain(dOut + 1.45f, 0.0f, 1.0f);
                float ringCov = outerEdge * innerEdge;
                if (ringCov > 0.0f) {
                    row[pxi] = blendRgb565Alpha(COL_IOS_BORDER, row[pxi], (uint8_t)(215.0f * ringCov));
                }
            }

            // 2. Smooth rounded inner charge fill pill
            if (fillW > 0.5f) {
                float dIn = roundedBoxSdf(px - fillCx, py - cy, fillW * 0.5f, inH * 0.5f, fillR);
                if (dIn < 0.7f) {
                    float cov = constrain(0.5f - dIn, 0.0f, 1.0f);
                    if (cov > 0.0f) {
                        row[pxi] = blendRgb565Alpha(fillCol, row[pxi], (uint8_t)(255.0f * cov));
                    }
                }
            }

            // 3. Signature iPhone detached curved positive terminal cap on right (1.5px gap)
            float capX = bx + bw + 1.5f;
            if (px >= capX - 0.5f) {
                float dx = px - capX;
                float dy = py - cy;
                float dCap = sqrtf((dx * dx) / (1.8f * 1.8f) + (dy * dy) / (2.5f * 2.5f)) - 1.0f;
                if (dCap < 0.35f) {
                    float leftClip = constrain(px - capX + 0.4f, 0.0f, 1.0f);
                    float capCov = constrain((0.35f - dCap) / 0.55f, 0.0f, 1.0f) * leftClip;
                    if (capCov > 0.0f) {
                        row[pxi] = blendRgb565Alpha(COL_IOS_BORDER, row[pxi], (uint8_t)(195.0f * capCov));
                    }
                }
            }
        }
    }

    // Optional minimalist white iOS charging lightning bolt centered inside
    if (charging) {
        int lx = (int)roundf(cx);
        int ly = (int)roundf(cy);
        fillRectFb(lx,     ly - 4, 2, 2, COL_WHITE);
        fillRectFb(lx - 1, ly - 2, 2, 2, COL_WHITE);
        fillRectFb(lx - 2, ly,     5, 1, COL_WHITE);
        fillRectFb(lx,     ly + 1, 2, 2, COL_WHITE);
        fillRectFb(lx - 1, ly + 3, 2, 2, COL_WHITE);
    }
}

// Crisp white double-triangle fast-forward icon (▶▶) inside Facebook-blue circular button
void DisplayUi::drawFastForwardIcon(int cx, int cy, uint16_t color) {
    // Left triangle: apex at (cx, cy), base at x = cx - 9, half-height = 7
    // Right triangle: apex at (cx + 10, cy), base at x = cx + 1, half-height = 7
    const int halfH = 7;
    const int triW = 9;
    const int offsets[2] = { -9, 1 };

    for (int t = 0; t < 2; ++t) {
        int baseX = cx + offsets[t];
        for (int dy = -halfH; dy <= halfH; ++dy) {
            int py = cy + dy;
            if (py < 0 || py >= LCD_HEIGHT) continue;
            // Width tapers linearly from triW at dy=0 to 1 at |dy|=halfH
            float span = (float)triW * (1.0f - (float)abs(dy) / (float)(halfH + 0.5f));
            int w = (int)roundf(span);
            if (w < 1) w = 1;
            uint16_t *row = _fb + py * LCD_WIDTH;
            for (int dx = 0; dx < w; ++dx) {
                int px = baseX + dx;
                if (px >= 0 && px < LCD_WIDTH) row[px] = color;
            }
        }
    }
}

// Crisp white return / back U-turn arrow icon (↩) inside Facebook-blue circular button
void DisplayUi::drawReturnIcon(int cx, int cy, uint16_t color) {
    // Clean rounded U-turn arrow:
    //   Top horizontal shaft: x = cx-4 .. cx+4, y = cy-6..cy-4 (3px thick)
    //   Left arrowhead at (cx-9, cy-5): pointing left
    //   Right semicircular curve: center (cx+4, cy), outerR=6.5, innerR=3.5
    //   Bottom horizontal tail: x = cx-5 .. cx+4, y = cy+4..cy+6 (3px thick)
    fillRectFb(cx - 4, cy - 6, 9, 3, color);
    fillRectFb(cx - 5, cy + 4, 10, 3, color);

    // Semicircular right bend (x >= cx + 4)
    int arcCx = cx + 4;
    int arcCy = cy;
    for (int dy = -7; dy <= 7; ++dy) {
        int py = arcCy + dy;
        if (py < 0 || py >= LCD_HEIGHT) continue;
        uint16_t *row = _fb + py * LCD_WIDTH;
        for (int dx = 0; dx <= 8; ++dx) {
            int px = arcCx + dx;
            if (px < 0 || px >= LCD_WIDTH) continue;
            float d = sqrtf((float)(dx * dx + dy * dy));
            if (d >= 3.6f && d <= 6.6f) {
                row[px] = color;
            } else if (d > 3.0f && d < 3.6f) {
                row[px] = blendRgb565Alpha(color, row[px], (uint8_t)(255.0f * (d - 3.0f) / 0.6f));
            } else if (d > 6.6f && d < 7.3f) {
                row[px] = blendRgb565Alpha(color, row[px], (uint8_t)(255.0f * (7.3f - d) / 0.7f));
            }
        }
    }

    // Crisp left-pointing arrowhead centered at y = cy - 5, tip at cx - 10
    int tipX = cx - 10;
    int tipY = cy - 5;
    for (int col = 0; col <= 6; ++col) {
        int px = tipX + col;
        if (px < 0 || px >= LCD_WIDTH) continue;
        int half = col;
        if (half > 5) half = 5;
        for (int dy = -half; dy <= half; ++dy) {
            int py = tipY + dy;
            if (py >= 0 && py < LCD_HEIGHT) {
                _fb[py * LCD_WIDTH + px] = color;
            }
        }
    }
}

// Crisp white speaker + diagonal slash mute icon inside Facebook-blue circular button
void DisplayUi::drawMuteSpeakerIcon(int cx, int cy, uint16_t color, uint16_t bgCol) {
    // 1. Speaker box (left): x = cx-9..cx-5, y = cy-3..cy+3
    fillRectFb(cx - 9, cy - 3, 5, 7, color);

    // 2. Speaker cone (flaring right): x = cx-4..cx+3, halfH ramps from 3 to 8
    for (int col = 0; col <= 7; ++col) {
        int px = cx - 4 + col;
        if (px < 0 || px >= LCD_WIDTH) continue;
        int halfH = 3 + (col * 5) / 7;
        for (int dy = -halfH; dy <= halfH; ++dy) {
            int py = cy + dy;
            if (py >= 0 && py < LCD_HEIGHT) {
                _fb[py * LCD_WIDTH + px] = color;
            }
        }
    }

    // 3. Two small muted sound-wave arcs (cut by slash) on right for unmistakable speaker silhouette
    for (int dy = -5; dy <= 5; ++dy) {
        int py = cy + dy;
        if (py < 0 || py >= LCD_HEIGHT) continue;
        for (int dx = 5; dx <= 8; ++dx) {
            int px = cx + dx;
            if (px < 0 || px >= LCD_WIDTH) continue;
            float d = sqrtf((float)((dx - 2) * (dx - 2) + dy * dy));
            if (d >= 4.2f && d <= 5.8f) {
                _fb[py * LCD_WIDTH + px] = color;
            }
        }
    }

    // 4. Clean diagonal slash from top-left (cx-10, cy-10) to bottom-right (cx+10, cy+10)
    //    First draw subtle bgCol gap right next to slash, then crisp white slash on top
    for (int s = -10; s <= 10; ++s) {
        int sx = cx + s;
        int sy = cy + s;
        // Cutout shadow just below-left of slash
        for (int k = 1; k <= 2; ++k) {
            int bx = sx - k, by = sy + k;
            if (bx >= 0 && bx < LCD_WIDTH && by >= 0 && by < LCD_HEIGHT) {
                _fb[by * LCD_WIDTH + bx] = bgCol;
            }
        }
    }
    for (int s = -10; s <= 10; ++s) {
        int sx = cx + s;
        int sy = cy + s;
        for (int dy = -1; dy <= 1; ++dy) {
            for (int dx = -1; dx <= 1; ++dx) {
                if (abs(dx) + abs(dy) <= 1) {
                    int px = sx + dx, py = sy + dy;
                    if (px >= 0 && px < LCD_WIDTH && py >= 0 && py < LCD_HEIGHT) {
                        _fb[py * LCD_WIDTH + px] = color;
                    }
                }
            }
        }
    }
}

// ---- JPEGDEC integration ----
static int jpegDrawTrampoline(JPEGDRAW *pDraw) {
    if (!pDraw || !pDraw->pUser) return 0;
    uint16_t *fb = (uint16_t *)pDraw->pUser;
    int dstX = pDraw->x + s_jpegXOff;
    int dstY = pDraw->y + s_jpegYOff;
    int w = pDraw->iWidth;
    int h = pDraw->iHeight;
    uint16_t *src = pDraw->pPixels;

    for (int row = 0; row < h; ++row) {
        int y = dstY + row;
        if (y < 0 || y >= s_jpegMaxH || y >= LCD_HEIGHT) continue;
        int srcStart = 0;
        int xStart = dstX;
        int copyW = w;
        if (xStart < 0) {
            srcStart = -xStart;
            copyW += xStart;
            xStart = 0;
        }
        if (xStart + copyW > LCD_WIDTH) copyW = LCD_WIDTH - xStart;
        if (copyW > 0) {
            memcpy(fb + y * LCD_WIDTH + xStart, src + row * w + srcStart, copyW * sizeof(uint16_t));
        }
    }
    return 1;
}

bool DisplayUi::decodeJpegToFb(const uint8_t *jpgData, size_t jpgLen, int xOffset, int yOffset, int maxHeight) {
    if (!jpgData || jpgLen == 0 || !_fb) return false;
    s_jpegXOff = xOffset;
    s_jpegYOff = yOffset;
    s_jpegMaxH = maxHeight;
    if (s_jpeg.openRAM((uint8_t *)jpgData, (int)jpgLen, jpegDrawTrampoline)) {
        s_jpeg.setUserPointer(_fb);
        s_jpeg.setPixelType(RGB565_LITTLE_ENDIAN);
        s_jpeg.decode(0, 0, 0);
        s_jpeg.close();
        return true;
    }
    return false;
}

// ---- MBF1 2-bit AA Font Renderer ----
uint32_t DisplayUi::nextUtf8Codepoint(const char *&p) {
    uint8_t c = (uint8_t)*p;
    if (c == 0) return 0;
    if (c < 0x80) { p += 1; return c; }
    if ((c & 0xE0) == 0xC0 && p[1]) {
        uint32_t cp = ((uint32_t)(c & 0x1F) << 6) | ((uint8_t)p[1] & 0x3F);
        p += 2; return cp;
    }
    if ((c & 0xF0) == 0xE0 && p[1] && p[2]) {
        uint32_t cp = ((uint32_t)(c & 0x0F) << 12) | (((uint32_t)((uint8_t)p[1] & 0x3F)) << 6) | ((uint8_t)p[2] & 0x3F);
        p += 3; return cp;
    }
    if ((c & 0xF8) == 0xF0 && p[1] && p[2] && p[3]) {
        uint32_t cp = ((uint32_t)(c & 0x07) << 18) | (((uint32_t)((uint8_t)p[1] & 0x3F)) << 12)
                    | (((uint32_t)((uint8_t)p[2] & 0x3F)) << 6) | ((uint8_t)p[3] & 0x3F);
        p += 4; return cp;
    }
    p += 1;
    return '?';
}

bool DisplayUi::findGlyph(const uint8_t *fontData, size_t fontLen, uint32_t cp,
                          uint8_t &adv, uint8_t &w, uint8_t &h, int8_t &xOff, int8_t &yOff,
                          const uint8_t *&bitmapOut) const {
    if (!fontData || fontLen < 16) return false;
    uint32_t glyphCount = 0;
    memcpy(&glyphCount, fontData + 8, 4);
    if (glyphCount == 0) return false;

    const uint8_t *table = fontData + 16;
    int32_t lo = 0, hi = (int32_t)glyphCount - 1;
    while (lo <= hi) {
        int32_t mid = lo + ((hi - lo) >> 1);
        const uint8_t *ent = table + (size_t)mid * 12;
        uint32_t mcp = 0;
        memcpy(&mcp, ent, 4);
        if (mcp == cp) {
            uint32_t offAdv = 0;
            memcpy(&offAdv, ent + 4, 4);
            adv = (uint8_t)((offAdv >> 26) & 0x3F);
            uint32_t dataOff = offAdv & 0x03FFFFFF;
            w = ent[8];
            h = ent[9];
            xOff = (int8_t)ent[10];
            yOff = (int8_t)ent[11];
            bitmapOut = (w > 0 && h > 0 && dataOff < fontLen) ? (fontData + dataOff) : nullptr;
            return true;
        }
        if (mcp < cp) lo = mid + 1;
        else hi = mid - 1;
    }
    return false;
}

bool DisplayUi::lookupGlyph(uint32_t cp, uint8_t &adv, uint8_t &w, uint8_t &h,
                            int8_t &xOff, int8_t &yOff, const uint8_t *&bitmapOut) const {
    if (_extFont && findGlyph(_extFont, _extFontLen, cp, adv, w, h, xOff, yOff, bitmapOut)) {
        return true;
    }
    if (findGlyph(FLASH_FONT_MBF, FLASH_FONT_MBF_LEN, cp, adv, w, h, xOff, yOff, bitmapOut)) {
        return true;
    }
    return false;
}

int DisplayUi::measureTextWidth(const char *utf8) const {
    if (!utf8) return 0;
    int total = 0;
    const char *p = utf8;
    while (*p) {
        uint32_t cp = nextUtf8Codepoint(p);
        uint8_t adv = 10, w = 0, h = 0;
        int8_t xo = 0, yo = 0;
        const uint8_t *bm = nullptr;
        if (lookupGlyph(cp, adv, w, h, xo, yo, bm)) {
            total += adv;
        } else {
            total += (cp > 0x7F) ? 18 : 10;
        }
    }
    return total;
}

int DisplayUi::drawTextUtf8(int x, int y, const char *utf8, uint16_t fgColor, uint16_t bgColor, int maxX) {
    if (!utf8 || !_fb) return x;
    int cx = x;
    const char *p = utf8;
    while (*p) {
        uint32_t cp = nextUtf8Codepoint(p);
        if (cp == '\n' || cp == '\r') break;

        uint8_t adv = 0, w = 0, h = 0;
        int8_t xOff = 0, yOff = 0;
        const uint8_t *bm = nullptr;
        if (!lookupGlyph(cp, adv, w, h, xOff, yOff, bm)) {
            int fw = (cp > 0x7F) ? 14 : 8;
            if (cx + fw > maxX) break;
            fillRectFb(cx + 2, y + 4, fw - 4, 12, COL_TEXT_MUTED);
            fillRectFb(cx + 3, y + 5, fw - 6, 10, bgColor);
            cx += fw;
            continue;
        }
        if (cx + adv > maxX) break;

        if (bm && w > 0 && h > 0) {
            int idx = 0;
            for (int row = 0; row < h; ++row) {
                int py = y + yOff + row;
                if (py < 0 || py >= LCD_HEIGHT) { idx += w; continue; }
                uint16_t *fbRow = _fb + py * LCD_WIDTH;
                for (int col = 0; col < w; ++col) {
                    uint8_t packed = bm[idx >> 2];
                    uint8_t q = (packed >> (6 - ((idx & 3) * 2))) & 0x03;
                    ++idx;
                    if (q == 0) continue;
                    int px = cx + xOff + col;
                    if (px >= 0 && px < LCD_WIDTH && px < maxX) {
                        fbRow[px] = blendRgb565(fgColor, fbRow[px], q);
                    }
                }
            }
        }
        cx += adv;
    }
    return cx;
}

// Muse Charm Luminous Glow Text Renderer:
//   1) Soft translucent dark pill scrim behind text (so white text pops over fox white fur!)
//   2) Subtle soft white-ice outer glow halo around every glyph stroke
//   3) Razor-sharp pure-white anti-aliased Microsoft JhengHei foreground
int DisplayUi::drawTextUtf8Glow(int x, int y, const char *utf8, uint16_t fgColor, int maxX, bool withScrim) {
    if (!utf8 || !utf8[0] || !_fb) return x;
    int tw = measureTextWidth(utf8);
    if (tw > maxX - x) tw = maxX - x;

    if (withScrim && tw > 0) {
        // Feathered translucent charcoal pill, dead-centered on JhengHei 18px visual center (y+13)
        fillRoundRectAlphaFb(x - 10, y, tw + 20, 26, 13, COL_BLACK, 135);
    }

    // Pass 1: Soft outer luminous glow halo (4-way + subtle diagonal aura)
    int cx = x;
    const char *p = utf8;
    while (*p) {
        uint32_t cp = nextUtf8Codepoint(p);
        if (cp == '\n' || cp == '\r') break;
        uint8_t adv = 0, w = 0, h = 0;
        int8_t xOff = 0, yOff = 0;
        const uint8_t *bm = nullptr;
        if (!lookupGlyph(cp, adv, w, h, xOff, yOff, bm)) { cx += (cp > 0x7F ? 14 : 8); continue; }
        if (cx + adv > maxX) break;
        if (bm && w > 0 && h > 0) {
            int idx = 0;
            for (int row = 0; row < h; ++row) {
                int by = y + yOff + row;
                for (int col = 0; col < w; ++col) {
                    uint8_t packed = bm[idx >> 2];
                    uint8_t q = (packed >> (6 - ((idx & 3) * 2))) & 0x03;
                    ++idx;
                    if (q < 2) continue;
                    int bx = cx + xOff + col;
                    // Cardinal glow (+1/-1)
                    static const int8_t dx4[4] = {-1, 1, 0, 0};
                    static const int8_t dy4[4] = {0, 0, -1, 1};
                    for (int k = 0; k < 4; ++k) {
                        int gx = bx + dx4[k], gy = by + dy4[k];
                        if (gx >= 0 && gx < LCD_WIDTH && gy >= 0 && gy < LCD_HEIGHT) {
                            _fb[gy * LCD_WIDTH + gx] = blendRgb565Alpha(COL_GLOW_ICE, _fb[gy * LCD_WIDTH + gx], 52);
                        }
                    }
                    // Outer soft halo (+2/-2)
                    static const int8_t dxO[4] = {-2, 2, 0, 0};
                    static const int8_t dyO[4] = {0, 0, -2, 2};
                    for (int k = 0; k < 4; ++k) {
                        int gx = bx + dxO[k], gy = by + dyO[k];
                        if (gx >= 0 && gx < LCD_WIDTH && gy >= 0 && gy < LCD_HEIGHT) {
                            _fb[gy * LCD_WIDTH + gx] = blendRgb565Alpha(COL_GLOW_ICE, _fb[gy * LCD_WIDTH + gx], 24);
                        }
                    }
                }
            }
        }
        cx += adv;
    }

    // Pass 2: Crisp foreground text
    return drawTextUtf8(x, y, utf8, fgColor, COL_BLACK, maxX);
}

// ---- High-level V2 Screen Renderers ----
void DisplayUi::renderAnimFrame(const uint8_t *jpgData, size_t jpgLen,
                                const char *statusText,
                                WifiUiDot wifiDot,
                                int batPercent, bool charging,
                                uint16_t audioRms, bool showWaveform) {
    // Pure black canvas across full 240x284 screen (NO bottom status bar!)
    fillRectFb(0, 0, LCD_WIDTH, LCD_HEIGHT, COL_BLACK);

    // Auto-detect frame height:
    //   - Full-screen 240x284 (idle): decoded edge-to-edge at y=0
    //   - Native 240x240 (waking/working/making/celebrate): aligned flush to bottom (y=44)
    if (jpgData && jpgLen > 0) {
        int imgH = 240;
        if (s_jpeg.openRAM((uint8_t *)jpgData, (int)jpgLen, jpegDrawTrampoline)) {
            imgH = s_jpeg.getHeight();
            int yOff = (imgH >= LCD_HEIGHT) ? 0 : (LCD_HEIGHT - imgH);
            s_jpegXOff = 0;
            s_jpegYOff = yOff;
            s_jpegMaxH = LCD_HEIGHT;
            s_jpeg.setUserPointer(_fb);
            s_jpeg.setPixelType(RGB565_LITTLE_ENDIAN);
            s_jpeg.decode(0, 0, 0);
            s_jpeg.close();
        }
    }

    // Symmetric top status row inset cleanly inside rounded bezel corners:
    //   Left : Wi-Fi dot centered at (32, 18) -> 28px from left edge
    //   Right: iOS battery icon at x=182..212, y=12..25 -> 28px from right edge, cy=18.5
    drawWifiDot(32, 18, wifiDot, 4);
    if (batPercent >= 0) {
        drawBatteryOverlay(212, 12, batPercent, charging);
    }

    // Optional live audio waveform pill centered between Wi-Fi dot and battery during LISTENING
    if (showWaveform) {
        memmove(&_waveHistory[0], &_waveHistory[1], sizeof(_waveHistory) - sizeof(_waveHistory[0]));
        _waveHistory[9] = audioRms;
        fillRoundRectAlphaFb(78, 9, 84, 20, 10, COL_PILL_GRAY, 175);
        for (int i = 0; i < 10; ++i) {
            int barH = map(min((int)_waveHistory[i], 4500), 0, 4500, 3, 14);
            int bx = 88 + i * 7;
            int by = 19 - barH / 2;
            fillRectFb(bx, by, 4, barH, (i >= 7 && barH > 6) ? COL_ACCENT : COL_WHITE);
        }
    }

    // Glowing white status text centered cleanly near bottom of screen (NO solid bar!)
    if (statusText && statusText[0]) {
        int tw = measureTextWidth(statusText);
        int tx = (LCD_WIDTH - tw) / 2;
        if (tx < 16) tx = 16;
        drawTextUtf8Glow(tx, 248, statusText, COL_WHITE, 224, true);
    }

    flushToLcd();
}

void DisplayUi::renderReplyPage(const char *pageText, int pageIdx, int totalPages,
                                WifiUiDot wifiDot, int batPercent, bool charging,
                                bool showMuteBtn) {
    // Pure black background (exact Reference Image #2 aesthetic!)
    fillRectFb(0, 0, LCD_WIDTH, LCD_HEIGHT, COL_BLACK);

    // Symmetric top row: Wi-Fi dot (left) + iOS battery (right), both inset 28px from edges
    drawWifiDot(32, 16, wifiDot, 3);
    if (batPercent >= 0) {
        drawBatteryOverlay(212, 10, batPercent, charging);
    }

    // Crisp white Traditional Chinese reply text (Microsoft JhengHei Bold, up to 6 lines: y=32..164)
    // Leaves clean margin below top icons AND above the Mute button (y=174) & fox ears (y=210)!
    int y = 32;
    const char *p = pageText ? pageText : "";
    int lineCount = 0;
    while (*p && lineCount < 6) {
        const char *nl = strchr(p, '\n');
        char lineBuf[128];
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        if (len >= sizeof(lineBuf)) len = sizeof(lineBuf) - 1;
        memcpy(lineBuf, p, len);
        lineBuf[len] = '\0';

        drawTextUtf8(12, y, lineBuf, COL_WHITE, COL_BLACK, 228);
        y += 22;
        lineCount++;
        if (!nl) break;
        p = nl + 1;
    }

    // Bottom-center: Fox half-head (96x74) peeking up from bottom of screen!
    decodeJpegToFb(REPLY_HEAD_JPG, REPLY_HEAD_JPG_LEN, 72, 210, LCD_HEIGHT);

    // Bottom-left (left of fox head): clean white "1/3" page indicator, aligned with blue button (cy=248)
    char pgBuf[16];
    snprintf(pgBuf, sizeof(pgBuf), "%d/%d", pageIdx + 1, max(1, totalPages));
    int pgW = measureTextWidth(pgBuf);
    int pgX = (72 - pgW) / 2;
    if (pgX < 6) pgX = 6;
    drawTextUtf8(pgX, 235, pgBuf, COL_WHITE, COL_BLACK, 70);

    // Bottom-right (right of fox head): Facebook-blue circular button (▶▶ / ↩)
    const int btnCx = 204;
    const int btnCy = 248;
    const int btnR  = 22;
    fillCircleAA(btnCx, btnCy, btnR, COL_FB_BLUE);
    if (pageIdx + 1 < totalPages) {
        drawFastForwardIcon(btnCx, btnCy, COL_WHITE);
    } else {
        drawReturnIcon(btnCx, btnCy, COL_WHITE);
    }

    // Directly ABOVE the Next-Page button: identical circular Mute button while TTS is playing!
    // Pressing it unconditionally stops voice playback and makes this button disappear until next Q&A.
    if (showMuteBtn) {
        const int muteCy = 196;
        fillCircleAA(btnCx, muteCy, btnR, COL_FB_BLUE);
        drawMuteSpeakerIcon(btnCx, muteCy, COL_WHITE, COL_FB_BLUE);
    }

    flushToLcd();
}

void DisplayUi::renderErrorScreen(const uint8_t *avatarJpg, size_t avatarLen,
                                  const char *errorTitle, const char *errorDetail,
                                  bool allowRetry,
                                  WifiUiDot wifiDot, int batPercent, bool charging) {
    // Pure-black V2 dark mode error view
    fillRectFb(0, 0, LCD_WIDTH, LCD_HEIGHT, COL_BLACK);

    // Show fox half-head cleanly at top-center
    (void)avatarJpg;
    (void)avatarLen;
    decodeJpegToFb(REPLY_HEAD_JPG, REPLY_HEAD_JPG_LEN, 72, 26, 120);

    drawWifiDot(32, 18, wifiDot, 4);
    if (batPercent >= 0) {
        drawBatteryOverlay(212, 12, batPercent, charging);
    }

    // Error title & detail centered in crisp dark-mode typography
    const char *title = errorTitle ? errorTitle : "發生錯誤";
    int tw = measureTextWidth(title);
    drawTextUtf8(max(12, (LCD_WIDTH - tw) / 2), 124, title, COL_RED, COL_BLACK, 228);

    if (errorDetail && errorDetail[0]) {
        int dw = measureTextWidth(errorDetail);
        drawTextUtf8(max(12, (LCD_WIDTH - dw) / 2), 156, errorDetail, COL_WHITE, COL_BLACK, 228);
    }

    // Sleek rounded dark-mode buttons at bottom (y=226, h=38 -> center=245, text y=232)
    if (allowRetry) {
        fillRoundRectAlphaFb(16, 226, 98, 38, 19, COL_FB_BLUE, 255);
        int rw = measureTextWidth("重試");
        drawTextUtf8(16 + (98 - rw) / 2, 232, "重試", COL_WHITE, COL_FB_BLUE, 114);

        fillRoundRectAlphaFb(126, 226, 98, 38, 19, COL_BTN_BACK, 255);
        int bw = measureTextWidth("返回");
        drawTextUtf8(126 + (98 - bw) / 2, 232, "返回", COL_WHITE, COL_BTN_BACK, 224);
    } else {
        fillRoundRectAlphaFb(52, 226, 136, 38, 19, COL_BTN_BACK, 255);
        int bw = measureTextWidth("返回");
        drawTextUtf8(52 + (136 - bw) / 2, 232, "返回", COL_WHITE, COL_BTN_BACK, 188);
    }

    flushToLcd();
}

std::vector<String> DisplayUi::paginateText(const String &utf8Text, int maxWidthPx, int maxLinesPerPage) {
    std::vector<String> pages;
    String curPage;
    String curLine;
    int curLineW = 0;
    int lineCount = 0;

    auto flushLine = [&](bool forceNewPage) {
        if (curPage.length() > 0) curPage += '\n';
        curPage += curLine;
        curLine = "";
        curLineW = 0;
        lineCount++;
        if (forceNewPage || lineCount >= maxLinesPerPage) {
            if (curPage.length() > 0) pages.push_back(curPage);
            curPage = "";
            lineCount = 0;
        }
    };

    const char *p = utf8Text.c_str();
    while (*p) {
        const char *charStart = p;
        uint32_t cp = nextUtf8Codepoint(p);
        size_t charBytes = (size_t)(p - charStart);

        if (cp == '\r') continue;
        if (cp == '\n') {
            flushLine(false);
            continue;
        }

        uint8_t adv = 10, w = 0, h = 0;
        int8_t xo = 0, yo = 0;
        const uint8_t *bm = nullptr;
        int cw = lookupGlyph(cp, adv, w, h, xo, yo, bm) ? (int)adv : (cp > 0x7F ? 18 : 10);

        if (curLineW + cw > maxWidthPx && curLine.length() > 0) {
            flushLine(false);
        }
        curLine.concat(charStart, charBytes);
        curLineW += cw;
    }

    if (curLine.length() > 0 || curPage.length() > 0) {
        if (curLine.length() > 0) {
            if (curPage.length() > 0) curPage += '\n';
            curPage += curLine;
        }
        if (curPage.length() > 0) pages.push_back(curPage);
    }

    if (pages.empty()) pages.push_back("（無回覆內容）");
    return pages;
}
