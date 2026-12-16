#pragma once
#include <Arduino.h>

enum class TouchEventType {
    NONE,
    TAP,
    SWIPE_LEFT,
    SWIPE_RIGHT,
    LONG_PRESS
};

struct TouchEvent {
    TouchEventType type = TouchEventType::NONE;
    int16_t x = 0;
    int16_t y = 0;
};

class TouchCst816 {
public:
    bool begin();
    TouchEvent poll();
    void clearPending();

private:
    bool _present = false;
    bool _touching = false;
    int16_t _startX = 0, _startY = 0;
    int16_t _lastX = 0, _lastY = 0;
    uint32_t _touchDownMs = 0;
    bool _longFired = false;
    uint32_t _lastPollMs = 0;

    bool readPoint(bool &pressed, int16_t &x, int16_t &y);
};

extern TouchCst816 touch;
