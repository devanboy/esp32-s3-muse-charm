#include "touch_cst816.h"
#include "board_config.h"
#include <Wire.h>

TouchCst816 touch;

static volatile bool s_touchIrq = false;
static void IRAM_ATTR touchIsr() {
    s_touchIrq = true;
}

void TouchCst816::clearPending() {
    s_touchIrq = false;
    _touching = false;
    _longFired = false;
}

bool TouchCst816::begin() {
    pinMode(PIN_TP_RST, OUTPUT);
    pinMode(PIN_TP_INT, INPUT_PULLUP);

    // Hardware reset CST816D
    digitalWrite(PIN_TP_RST, LOW);
    delay(15);
    digitalWrite(PIN_TP_RST, HIGH);
    delay(60);

    attachInterrupt(digitalPinToInterrupt(PIN_TP_INT), touchIsr, FALLING);

    // Probe I2C address 0x15 (CST816D may sleep until touched, so don't fail hard)
    Wire.beginTransmission(I2C_ADDR_CST816D);
    if (Wire.endTransmission() == 0) {
        _present = true;
        // Disable auto-sleep briefly or read chip ID 0xA7
        Wire.beginTransmission(I2C_ADDR_CST816D);
        Wire.write(0xA7);
        if (Wire.endTransmission(false) == 0 && Wire.requestFrom((uint8_t)I2C_ADDR_CST816D, (uint8_t)1) == 1) {
            uint8_t id = Wire.read();
            Serial.printf("[TOUCH] CST816D detected, chip_id=0x%02X\n", id);
        }
    } else {
        Serial.println("[TOUCH] CST816D sleeping/not responding at boot (will wake on touch IRQ)");
        _present = true; // CST816 sleeps until touched
    }
    return true;
}

bool TouchCst816::readPoint(bool &pressed, int16_t &x, int16_t &y) {
    pressed = false;
    Wire.beginTransmission(I2C_ADDR_CST816D);
    Wire.write(0x02); // Reg 0x02: finger num, 0x03..0x06: X/Y
    if (Wire.endTransmission(false) != 0) return false;
    if (Wire.requestFrom((uint8_t)I2C_ADDR_CST816D, (uint8_t)5) != 5) return false;

    uint8_t fingers = Wire.read();
    uint8_t xh = Wire.read();
    uint8_t xl = Wire.read();
    uint8_t yh = Wire.read();
    uint8_t yl = Wire.read();

    if (fingers > 0 && fingers <= 2) {
        pressed = true;
        x = ((xh & 0x0F) << 8) | xl;
        y = ((yh & 0x0F) << 8) | yl;
    }
    return true;
}

TouchEvent TouchCst816::poll() {
    TouchEvent ev;
    uint32_t now = millis();
    if (!s_touchIrq && !_touching) return ev;
    if (now - _lastPollMs < 20) return ev;
    _lastPollMs = now;
    s_touchIrq = false;

    bool pressed = false;
    int16_t x = 0, y = 0;
    bool ok = readPoint(pressed, x, y);
    if (!ok) {
        if (_touching && (now - _touchDownMs > 80)) {
            // Finger lifted and chip went back to sleep
            pressed = false;
        } else {
            return ev;
        }
    }

    if (pressed) {
        if (!_touching) {
            _touching = true;
            _startX = _lastX = x;
            _startY = _lastY = y;
            _touchDownMs = now;
            _longFired = false;
        } else {
            _lastX = x;
            _lastY = y;
            if (!_longFired && (now - _touchDownMs >= 750)) {
                int dx = abs(_lastX - _startX);
                int dy = abs(_lastY - _startY);
                if (dx < 25 && dy < 25) {
                    _longFired = true;
                    ev.type = TouchEventType::LONG_PRESS;
                    ev.x = _lastX;
                    ev.y = _lastY;
                    return ev;
                }
            }
        }
    } else if (_touching) {
        _touching = false;
        if (!_longFired) {
            int dx = _lastX - _startX;
            int dy = _lastY - _startY;
            if (abs(dx) > 40 && abs(dx) > abs(dy)) {
                ev.type = (dx < 0) ? TouchEventType::SWIPE_LEFT : TouchEventType::SWIPE_RIGHT;
            } else {
                ev.type = TouchEventType::TAP;
            }
            ev.x = _lastX;
            ev.y = _lastY;
        }
    }
    return ev;
}
