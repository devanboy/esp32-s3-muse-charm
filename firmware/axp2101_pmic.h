#pragma once
#include <Arduino.h>

class Axp2101Pmic {
public:
    bool begin();

    // Telemetry
    bool isPresent() const { return _present; }
    int  getBatteryPercent();       // 0..100, or -1 if unavailable
    int  getBatteryVoltageMv();     // mV
    int  getVbusVoltageMv();        // mV
    bool isCharging();
    bool isDischarging();
    bool isVbusPresent();
    bool isBatteryConnected();

    // Power Key IRQ polling (non-blocking)
    bool pollPwrKeyShortPress();
    bool pollPwrKeyLongPress();
    void clearIrqs();

    // Rail & Shutdown Control
    void setMicRailEnabled(bool enable);  // ALDO1 3.3V
    void powerOff();                      // Full AXP2101 hardware shutdown

    void dumpStatus();

private:
    bool _present = false;
    bool _shortPressPending = false;
    bool _longPressPending  = false;

    bool writeReg(uint8_t reg, uint8_t val);
    bool readReg(uint8_t reg, uint8_t &val);
    bool updateBits(uint8_t reg, uint8_t mask, uint8_t val);
    void readIrqRegisters();
};

extern Axp2101Pmic pmic;
