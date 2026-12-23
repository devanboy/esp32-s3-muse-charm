#include "axp2101_pmic.h"
#include "board_config.h"
#include <Wire.h>
#define XPOWERS_CHIP_AXP2101
#include <XPowersLib.h>

Axp2101Pmic pmic;
static XPowersAXP2101 s_pmu;

bool Axp2101Pmic::writeReg(uint8_t reg, uint8_t val) {
    return s_pmu.writeRegister(reg, val) == 0;
}

bool Axp2101Pmic::readReg(uint8_t reg, uint8_t &val) {
    int r = s_pmu.readRegister(reg);
    if (r < 0) return false;
    val = (uint8_t)r;
    return true;
}

bool Axp2101Pmic::updateBits(uint8_t reg, uint8_t mask, uint8_t val) {
    uint8_t cur = 0;
    if (!readReg(reg, cur)) return false;
    cur = (cur & ~mask) | (val & mask);
    return writeReg(reg, cur);
}

bool Axp2101Pmic::begin() {
    // Attempt to ensure AXP2101 is on Register Page 0 (REG 0xFF = 0x00) in case PMIC latched a page
    Wire.beginTransmission(I2C_ADDR_AXP2101);
    Wire.write(0xFF);
    Wire.write(0x00);
    Wire.endTransmission(true);
    delay(10);

    bool ok = false;
    for (int attempt = 0; attempt < 5; ++attempt) {
        if (s_pmu.begin(Wire, AXP2101_SLAVE_ADDRESS, PIN_I2C_SDA, PIN_I2C_SCL)) {
            ok = true;
            break;
        }
        delay(30);
    }
    if (!ok) {
        Serial.printf("[PMIC] XPowersAXP2101 begin failed (chip_id=0x%02X); forcing ALDO1=3.3V directly\n", s_pmu.getChipID());
        // Direct fallback per XiaoZhi Waveshare 1.83 BSP: ensure ALDO1 (MIC 3.3V) is powered
        Wire.beginTransmission(I2C_ADDR_AXP2101); Wire.write(0x92); Wire.write((3300 - 500) / 100); Wire.endTransmission();
        Wire.beginTransmission(I2C_ADDR_AXP2101); Wire.write(0x90); Wire.write(0x01); Wire.endTransmission();
        _present = false;
        return false;
    }
    Serial.printf("[PMIC] XPowersAXP2101 OK! chip_id=0x%02X\n", s_pmu.getChipID());
    _present = true;

    // Power rails per Waveshare 01_AXP2101 & XiaoZhi BSP: ensure DC1=3.3V + ALDO1=3.3V (MIC!)
    // IMPORTANT: Do NOT disable factory DCDC/ALDO/BLDO/DLDO rails — one of them supplies
    // the onboard ES7210 / MEMS mic analog rail on this board revision!
    s_pmu.setDC1Voltage(3300);
    s_pmu.enableDC1();
    s_pmu.setALDO1Voltage(3300);
    s_pmu.enableALDO1();

    // Charger & ADC telemetry
    s_pmu.disableTSPinMeasure();
    s_pmu.enableBattDetection();
    s_pmu.enableVbusVoltageMeasure();
    s_pmu.enableBattVoltageMeasure();
    s_pmu.enableSystemVoltageMeasure();
    s_pmu.setPrechargeCurr(XPOWERS_AXP2101_PRECHARGE_50MA);
    s_pmu.setChargerConstantCurr(XPOWERS_AXP2101_CHG_CUR_400MA);
    s_pmu.setChargerTerminationCurr(XPOWERS_AXP2101_CHG_ITERM_25MA);
    s_pmu.setChargeTargetVoltage(XPOWERS_AXP2101_CHG_VOL_4V2);

    // Power key: hold 4s to power off, enable short/long IRQ
    s_pmu.setPowerKeyPressOffTime(XPOWERS_POWEROFF_4S);
    s_pmu.setPowerKeyPressOnTime(XPOWERS_POWERON_128MS);
    s_pmu.disableIRQ(XPOWERS_AXP2101_ALL_IRQ);
    s_pmu.clearIrqStatus();
    s_pmu.enableIRQ(XPOWERS_AXP2101_PKEY_SHORT_IRQ | XPOWERS_AXP2101_PKEY_LONG_IRQ);

    return true;
}

void Axp2101Pmic::setMicRailEnabled(bool enable) {
    if (_present) {
        if (enable) {
            s_pmu.setALDO1Voltage(3300);
            s_pmu.enableALDO1();
        } else {
            s_pmu.disableALDO1();
        }
        return;
    }
    // Even if _present was false at boot, force ALDO1 via raw Wire (preserving other LDO bits!)
    if (enable) {
        Wire.beginTransmission(I2C_ADDR_AXP2101);
        Wire.write(0x92);
        Wire.write((3300 - 500) / 100);
        Wire.endTransmission(true);

        uint8_t r90 = 0x40;
        Wire.beginTransmission(I2C_ADDR_AXP2101);
        Wire.write(0x90);
        if (Wire.endTransmission(false) == 0 && Wire.requestFrom((uint8_t)I2C_ADDR_AXP2101, (uint8_t)1, (uint8_t)true) == 1) {
            r90 = Wire.read();
        }
        Wire.beginTransmission(I2C_ADDR_AXP2101);
        Wire.write(0x90);
        Wire.write((uint8_t)(r90 | 0x01));
        Wire.endTransmission(true);
    }
}

void Axp2101Pmic::clearIrqs() {
    if (!_present) return;
    s_pmu.clearIrqStatus();
}

void Axp2101Pmic::readIrqRegisters() {
    if (!_present) return;
    s_pmu.getIrqStatus();
    if (s_pmu.isPekeyShortPressIrq()) _shortPressPending = true;
    if (s_pmu.isPekeyLongPressIrq())  _longPressPending  = true;
    s_pmu.clearIrqStatus();
}

bool Axp2101Pmic::pollPwrKeyShortPress() {
    readIrqRegisters();
    if (_shortPressPending) {
        _shortPressPending = false;
        return true;
    }
    return false;
}

bool Axp2101Pmic::pollPwrKeyLongPress() {
    readIrqRegisters();
    if (_longPressPending) {
        _longPressPending = false;
        return true;
    }
    return false;
}

int Axp2101Pmic::getBatteryPercent() {
    if (!_present) return -1;
    int pct = s_pmu.getBatteryPercent();
    if (pct <= 0) {
        int mv = s_pmu.getBattVoltage();
        if (mv > 3350 && mv < 4500) {
            int est = ((mv - 3400) * 100) / (4180 - 3400);
            return constrain(est, 1, 100);
        }
    }
    return pct;
}

int Axp2101Pmic::getBatteryVoltageMv() {
    return _present ? (int)s_pmu.getBattVoltage() : -1;
}

int Axp2101Pmic::getVbusVoltageMv() {
    return _present ? (int)s_pmu.getVbusVoltage() : -1;
}

bool Axp2101Pmic::isVbusPresent() {
    return _present && s_pmu.isVbusIn();
}

bool Axp2101Pmic::isBatteryConnected() {
    return _present && s_pmu.isBatteryConnect();
}

bool Axp2101Pmic::isCharging() {
    return _present && s_pmu.isCharging();
}

bool Axp2101Pmic::isDischarging() {
    return _present && s_pmu.isDischarge();
}

void Axp2101Pmic::powerOff() {
    if (!_present) {
        begin();
    }
    Serial.println("[PMIC] Executing AXP2101 full hardware power-off (~20uA standby; press PWR to wake)...");
    Serial.flush();
    delay(30);

    if (_present) {
        // Ensure short press (128ms) on PWR button reliably wakes the Pin from hardware power-off
        s_pmu.setPowerKeyPressOnTime(XPOWERS_POWERON_128MS);
        s_pmu.clearIrqStatus();
        s_pmu.shutdown();
    } else {
        // Raw I2C fallback: switch to Page 0 (0xFF=0x00), then set bit 0 of REG 0x10 (COMMON_CONFIG)
        Wire.beginTransmission(I2C_ADDR_AXP2101);
        Wire.write(0xFF);
        Wire.write(0x00);
        Wire.endTransmission(true);
        delay(5);

        uint8_t r10 = 0;
        Wire.beginTransmission(I2C_ADDR_AXP2101);
        Wire.write(0x10);
        if (Wire.endTransmission(false) == 0 && Wire.requestFrom((uint8_t)I2C_ADDR_AXP2101, (uint8_t)1, (uint8_t)true) == 1) {
            r10 = Wire.read();
        }
        Wire.beginTransmission(I2C_ADDR_AXP2101);
        Wire.write(0x10);
        Wire.write((uint8_t)(r10 | 0x01));
        Wire.endTransmission(true);
    }
    delay(500);
}

void Axp2101Pmic::dumpStatus() {
    if (!_present) {
        Serial.println("[PMIC] Not present");
        return;
    }
    Serial.printf("[PMIC] Bat=%d%% (%dmV) Conn=%d Chg=%d VBUS=%dmV(%d) ALDO1=%s(%dmV)\n",
                  getBatteryPercent(), getBatteryVoltageMv(),
                  isBatteryConnected() ? 1 : 0,
                  isCharging() ? 1 : 0,
                  getVbusVoltageMv(), isVbusPresent() ? 1 : 0,
                  s_pmu.isEnableALDO1() ? "ON" : "OFF",
                  (int)s_pmu.getALDO1Voltage());
}
