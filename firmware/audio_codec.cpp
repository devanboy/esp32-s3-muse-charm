#include "audio_codec.h"
#include "board_config.h"
#include "config.h"
#include <Wire.h>
#include <math.h>
#include <driver/i2s_std.h>
#include <driver/i2s_tdm.h>
#include <esp_heap_caps.h>
#define MINIMP3_ONLY_MP3
#define MINIMP3_NO_SIMD
#define MINIMP3_IMPLEMENTATION
#include "minimp3.h"

AudioCodec audio;

static i2s_chan_handle_t s_txChan = nullptr;
static i2s_chan_handle_t s_rxChan = nullptr;

bool AudioCodec::i2cWrite(uint8_t addr, uint8_t reg, uint8_t val) {
    Wire.beginTransmission(addr);
    Wire.write(reg);
    Wire.write(val);
    return Wire.endTransmission() == 0;
}

bool AudioCodec::i2cRead(uint8_t addr, uint8_t reg, uint8_t &val) {
    Wire.beginTransmission(addr);
    Wire.write(reg);
    if (Wire.endTransmission(false) != 0) return false;
    if (Wire.requestFrom(addr, (uint8_t)1, (uint8_t)true) != 1) return false;
    val = Wire.read();
    return true;
}

bool AudioCodec::initI2s() {
    if (s_txChan && s_rxChan) return true;

    i2s_chan_config_t chanCfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    chanCfg.auto_clear = true;
    chanCfg.dma_desc_num = 8;
    chanCfg.dma_frame_num = 256;

    if (i2s_new_channel(&chanCfg, &s_txChan, &s_rxChan) != ESP_OK) {
        Serial.println("[AUDIO] i2s_new_channel failed");
        return false;
    }

    // Espressif i2s_tdm_std_mixmode_guide:
    // Full-duplex I2S_NUM_0 shares BCLK & WS between TX (ES8311 STD) and RX (ES7210 TDM).
    // Both MUST have identical BCLK = 16000 * 64 = 1,024,000 Hz and long-frame ws_width = 32:
    //   TX STD: 2 slots * 32-bit slot_bit_width (16-bit data) = 64 BCLKs/frame
    //   RX TDM: 4 slots * 16-bit slot_bit_width (16-bit data) = 64 BCLKs/frame
    i2s_std_config_t stdCfg = {
        .clk_cfg = {
            .sample_rate_hz = AUDIO_SAMPLE_RATE,
            .clk_src = I2S_CLK_SRC_DEFAULT,
            .ext_clk_freq_hz = 0,
            .mclk_multiple = I2S_MCLK_MULTIPLE_256, // 16kHz * 256 = 4.096 MHz
        },
        .slot_cfg = {
            .data_bit_width = I2S_DATA_BIT_WIDTH_16BIT,
            .slot_bit_width = I2S_SLOT_BIT_WIDTH_32BIT, // 2 * 32 = 64 BCLKs -> 1.024 MHz!
            .slot_mode = I2S_SLOT_MODE_STEREO,
            .slot_mask = I2S_STD_SLOT_BOTH,
            .ws_width = 32,
            .ws_pol = false,
            .bit_shift = true,
            .left_align = true,
            .big_endian = false,
            .bit_order_lsb = false,
        },
        .gpio_cfg = {
            .mclk = (gpio_num_t)PIN_I2S_MCLK,
            .bclk = (gpio_num_t)PIN_I2S_BCLK,
            .ws   = (gpio_num_t)PIN_I2S_WS,
            .dout = (gpio_num_t)PIN_I2S_DOUT,
            .din  = I2S_GPIO_UNUSED,
            .invert_flags = {
                .mclk_inv = false,
                .bclk_inv = false,
                .ws_inv   = false,
            },
        },
    };

    esp_err_t err = i2s_channel_init_std_mode(s_txChan, &stdCfg);
    if (err != ESP_OK) {
        Serial.printf("[AUDIO] i2s TX STD init failed: 0x%x\n", (int)err);
        return false;
    }

    i2s_tdm_config_t tdmCfg = {
        .clk_cfg = {
            .sample_rate_hz = AUDIO_SAMPLE_RATE,
            .clk_src = I2S_CLK_SRC_DEFAULT,
            .ext_clk_freq_hz = 0,
            .mclk_multiple = I2S_MCLK_MULTIPLE_256,
            .bclk_div = 4, // 4.096 MHz / 4 = 1.024 MHz (matches TX STD 64 BCLKs/frame)
        },
        .slot_cfg = {
            .data_bit_width = I2S_DATA_BIT_WIDTH_16BIT,
            .slot_bit_width = I2S_SLOT_BIT_WIDTH_16BIT, // 4 * 16 = 64 BCLKs -> 1.024 MHz!
            .slot_mode = I2S_SLOT_MODE_STEREO,
            .slot_mask = (i2s_tdm_slot_mask_t)(I2S_TDM_SLOT0 | I2S_TDM_SLOT1 | I2S_TDM_SLOT2 | I2S_TDM_SLOT3),
            .ws_width = 32, // Long frame (64/2 = 32), matches STD TX & ES7210 TDM I2S
            .ws_pol = false,
            .bit_shift = true,
            .left_align = false,
            .big_endian = false,
            .bit_order_lsb = false,
            .skip_mask = false,
            .total_slot = 4,
        },
        .gpio_cfg = {
            .mclk = (gpio_num_t)PIN_I2S_MCLK,
            .bclk = (gpio_num_t)PIN_I2S_BCLK,
            .ws   = (gpio_num_t)PIN_I2S_WS,
            .dout = I2S_GPIO_UNUSED,
            .din  = (gpio_num_t)PIN_I2S_DIN,
            .invert_flags = {
                .mclk_inv = false,
                .bclk_inv = false,
                .ws_inv   = false,
            },
        },
    };
    err = i2s_channel_init_tdm_mode(s_rxChan, &tdmCfg);
    if (err != ESP_OK) {
        Serial.printf("[AUDIO] i2s RX TDM init failed: 0x%x\n", (int)err);
        return false;
    }
    err = i2s_channel_enable(s_txChan);
    esp_err_t err2 = i2s_channel_enable(s_rxChan);
    if (err != ESP_OK || err2 != ESP_OK) {
        Serial.printf("[AUDIO] i2s enable failed: tx=0x%x rx=0x%x\n", (int)err, (int)err2);
        return false;
    }
    Serial.println("[AUDIO] I2S duplex OK (TX=STD 32b-slot, RX=TDM 4x16b-slot, BCLK=1.024MHz, WS=32)");
    return true;
}

bool AudioCodec::initEs8311() {
    // Verified against Espressif esp_codec_dev es8311.c (16kHz, MCLK=4.096MHz, Slave, 16-bit I2S)
    i2cWrite(I2C_ADDR_ES8311, 0x44, 0x08);
    if (!i2cWrite(I2C_ADDR_ES8311, 0x44, 0x08)) {
        Serial.println("[AUDIO] ES8311 not found at 0x18");
        return false;
    }

    bool ok = true;
    ok &= i2cWrite(I2C_ADDR_ES8311, 0x0D, 0xFA); // Power up analog reference
    ok &= i2cWrite(I2C_ADDR_ES8311, 0x01, 0x30); // Clocks off during cfg
    ok &= i2cWrite(I2C_ADDR_ES8311, 0x02, 0x00); // pre_div=1 (0x00), pre_multi=1x (0x00)
    ok &= i2cWrite(I2C_ADDR_ES8311, 0x03, 0x10); // fs_mode=0, adc_osr=0x10
    ok &= i2cWrite(I2C_ADDR_ES8311, 0x16, 0x24); // ADC scale
    ok &= i2cWrite(I2C_ADDR_ES8311, 0x04, 0x20); // dac_osr=0x20 (16kHz coeff)
    ok &= i2cWrite(I2C_ADDR_ES8311, 0x05, 0x00); // adc_div=1, dac_div=1
    ok &= i2cWrite(I2C_ADDR_ES8311, 0x06, 0x03); // bclk_div=4 -> reg = 4-1 = 3
    ok &= i2cWrite(I2C_ADDR_ES8311, 0x07, 0x00); // lrck_h = 0x00
    ok &= i2cWrite(I2C_ADDR_ES8311, 0x08, 0xFF); // lrck_l = 0xFF (256)
    ok &= i2cWrite(I2C_ADDR_ES8311, 0x0B, 0x00);
    ok &= i2cWrite(I2C_ADDR_ES8311, 0x0C, 0x00);
    ok &= i2cWrite(I2C_ADDR_ES8311, 0x10, 0x1F);
    ok &= i2cWrite(I2C_ADDR_ES8311, 0x11, 0x7F);
    ok &= i2cWrite(I2C_ADDR_ES8311, 0x00, 0x80); // Chip power on, Slave mode (bit6=0)
    ok &= i2cWrite(I2C_ADDR_ES8311, 0x01, 0x3F); // MCLK from MCLK pin, enable all clocks
    ok &= i2cWrite(I2C_ADDR_ES8311, 0x13, 0x10); // HP drive
    ok &= i2cWrite(I2C_ADDR_ES8311, 0x1B, 0x0A);
    ok &= i2cWrite(I2C_ADDR_ES8311, 0x1C, 0x6A);
    ok &= i2cWrite(I2C_ADDR_ES8311, 0x44, 0x08);
    ok &= i2cWrite(I2C_ADDR_ES8311, 0x0D, 0x01); // System normal

    // SDPIN (DAC): 16-bit (bits 4:2 = 0x0C), I2S Philips (bits 1:0 = 0x00), unmute
    ok &= i2cWrite(I2C_ADDR_ES8311, 0x09, 0x0C);
    ok &= i2cWrite(I2C_ADDR_ES8311, 0x0A, 0xCC); // SDPOUT tristate + muted (ES7210 drives DIN)

    // Enable DAC path (kept hardware-muted until playback for zero idle static)
    ok &= i2cWrite(I2C_ADDR_ES8311, 0x0E, 0x02);
    ok &= i2cWrite(I2C_ADDR_ES8311, 0x12, 0x00); // DAC power up
    ok &= i2cWrite(I2C_ADDR_ES8311, 0x37, 0x08); // DAC soft ramp
    ok &= i2cWrite(I2C_ADDR_ES8311, 0x31, 0x60); // DAC muted while idle
    ok &= i2cWrite(I2C_ADDR_ES8311, 0x32, 0xB4); // Pleasant gentle volume (-5dB)
    ok &= i2cWrite(I2C_ADDR_ES8311, 0x45, 0x00);

    Serial.printf("[AUDIO] ES8311 init %s\n", ok ? "OK" : "PARTIAL/ERR");
    return ok;
}

bool AudioCodec::initEs7210() {
    // Verified against Espressif esp_codec_dev es7210.c
    // Standard 2-ch I2S Philips 16-bit Slave mode (MIC1=L, MIC2=R)
    if (!i2cWrite(I2C_ADDR_ES7210, 0x00, 0xFF)) {
        Serial.println("[AUDIO] ES7210 not found at 0x40");
        return false;
    }
    delay(10);
    bool ok = true;
    ok &= i2cWrite(I2C_ADDR_ES7210, 0x00, 0x41); // Normal reset release
    ok &= i2cWrite(I2C_ADDR_ES7210, 0x01, 0x3F); // Clocks gated during setup
    ok &= i2cWrite(I2C_ADDR_ES7210, 0x09, 0x30); // Time control 0
    ok &= i2cWrite(I2C_ADDR_ES7210, 0x0A, 0x30); // Time control 1
    ok &= i2cWrite(I2C_ADDR_ES7210, 0x23, 0x2A); // ADC12 HPF2
    ok &= i2cWrite(I2C_ADDR_ES7210, 0x22, 0x0A); // ADC12 HPF1
    ok &= i2cWrite(I2C_ADDR_ES7210, 0x20, 0x0A); // ADC34 HPF2
    ok &= i2cWrite(I2C_ADDR_ES7210, 0x21, 0x2A); // ADC34 HPF1
    // CRITICAL: ES7210 REG 0x08 reset default is 0x10 (bit 4 MUST stay 1; only bit 0 = Slave/Master)!
    // Writing 0x00 wipes bit 4 and causes 14/16 zero-gating! Exact match to esp_codec_dev update_reg_bit(0x08, 0x01, 0x00).
    ok &= i2cWrite(I2C_ADDR_ES7210, 0x08, 0x10); // Slave mode (bit 0 = 0), preserve bit 4 = 1!
    ok &= i2cWrite(I2C_ADDR_ES7210, 0x40, 0x43); // Analog VDDA=3.3V, VMID 5K
    ok &= i2cWrite(I2C_ADDR_ES7210, 0x41, 0x70); // MIC12 bias 2.87V
    ok &= i2cWrite(I2C_ADDR_ES7210, 0x42, 0x70); // MIC34 bias 2.87V
    ok &= i2cWrite(I2C_ADDR_ES7210, 0x07, 0x20); // OSR = 0x20
    ok &= i2cWrite(I2C_ADDR_ES7210, 0x02, 0xC1); // DLL + MCLK div=1 (256x Fs)
    ok &= i2cWrite(I2C_ADDR_ES7210, 0x11, 0x60); // 16-bit (0x60), I2S Philips (0x00)
    ok &= i2cWrite(I2C_ADDR_ES7210, 0x12, 0x02); // TDM 4-slot mode (MIC1, MIC3, MIC2, MIC4) per XiaoZhi BSP

    // Enable MIC1..MIC4 at +33dB gain (0x10 = enable, 0x0B = 33dB)
    ok &= i2cWrite(I2C_ADDR_ES7210, 0x4B, 0x00); // MIC12 power ON
    ok &= i2cWrite(I2C_ADDR_ES7210, 0x4C, 0x00); // MIC34 power ON
    ok &= i2cWrite(I2C_ADDR_ES7210, 0x43, 0x1B); // MIC1 enable + 33dB
    ok &= i2cWrite(I2C_ADDR_ES7210, 0x44, 0x1B); // MIC2 enable + 33dB
    ok &= i2cWrite(I2C_ADDR_ES7210, 0x45, 0x1B); // MIC3 enable + 33dB
    ok &= i2cWrite(I2C_ADDR_ES7210, 0x46, 0x1B); // MIC4 enable + 33dB

    // Start low-power standby until recording starts
    _es7210Ok = ok;
    setEs7210Active(false);

    Serial.printf("[AUDIO] ES7210 init %s\n", ok ? "OK" : "PARTIAL/ERR");
    return ok;
}

void AudioCodec::setEs7210Active(bool active) {
    if (!_es7210Ok) return;
    if (active) {
        // CRITICAL: REG 0x01 bit 5 = MASTER_CLK_OFF (1 = OFF in Slave mode! 0x00 turns master clk ON and corrupts Slave I2S!)
        // Exact match to Espressif esp_codec_dev es7210.c (off_reg = 0x20)
        i2cWrite(I2C_ADDR_ES7210, 0x01, 0x20); // Enable ADC12/34 clocks, keep MASTER_CLK_OFF=1
        i2cWrite(I2C_ADDR_ES7210, 0x06, 0x00); // Power up digital
        i2cWrite(I2C_ADDR_ES7210, 0x40, 0x43); // Power up analog
        i2cWrite(I2C_ADDR_ES7210, 0x47, 0x08); // MIC1 power
        i2cWrite(I2C_ADDR_ES7210, 0x48, 0x08); // MIC2 power
        i2cWrite(I2C_ADDR_ES7210, 0x49, 0x08); // MIC3 power
        i2cWrite(I2C_ADDR_ES7210, 0x4A, 0x08); // MIC4 power
        i2cWrite(I2C_ADDR_ES7210, 0x4B, 0x00); // MIC12 bias on
        i2cWrite(I2C_ADDR_ES7210, 0x4C, 0x00); // MIC34 bias on
        i2cWrite(I2C_ADDR_ES7210, 0x43, 0x1B); // MIC1 enable + 33dB
        i2cWrite(I2C_ADDR_ES7210, 0x44, 0x1B); // MIC2 enable + 33dB
        i2cWrite(I2C_ADDR_ES7210, 0x45, 0x1B); // MIC3 enable + 33dB
        i2cWrite(I2C_ADDR_ES7210, 0x46, 0x1B); // MIC4 enable + 33dB
        i2cWrite(I2C_ADDR_ES7210, 0x40, 0x43);
        i2cWrite(I2C_ADDR_ES7210, 0x00, 0x71); // Trigger CSM
        i2cWrite(I2C_ADDR_ES7210, 0x00, 0x41);
        i2cWrite(I2C_ADDR_ES7210, 0x14, 0x00); // Unmute ADC34
        i2cWrite(I2C_ADDR_ES7210, 0x15, 0x00); // Unmute ADC12
    } else {
        i2cWrite(I2C_ADDR_ES7210, 0x14, 0x03); // Mute ADC34
        i2cWrite(I2C_ADDR_ES7210, 0x15, 0x03); // Mute ADC12
        i2cWrite(I2C_ADDR_ES7210, 0x47, 0xFF);
        i2cWrite(I2C_ADDR_ES7210, 0x48, 0xFF);
        i2cWrite(I2C_ADDR_ES7210, 0x49, 0xFF);
        i2cWrite(I2C_ADDR_ES7210, 0x4A, 0xFF);
        i2cWrite(I2C_ADDR_ES7210, 0x4B, 0xFF);
        i2cWrite(I2C_ADDR_ES7210, 0x4C, 0xFF);
        i2cWrite(I2C_ADDR_ES7210, 0x40, 0xC0); // Power down analog
        i2cWrite(I2C_ADDR_ES7210, 0x01, 0x7F); // Gate clocks
        i2cWrite(I2C_ADDR_ES7210, 0x06, 0x07); // Power down digital
    }
}

void AudioCodec::runMicDiag(uint32_t durationMs) {
    (void)durationMs;
    if (!_initialized || !s_rxChan) {
        Serial.println("[MICDIAG] Audio not initialized");
        return;
    }
    setSpeakerEnabled(false);
    setEs7210Active(true);
    delay(200);

    int16_t buf[640]; // 160 TDM 4-slot frames = 10ms @ 16kHz
    size_t br = 0;
    for (int i = 0; i < 10; ++i) i2s_channel_read(s_rxChan, buf, sizeof(buf), &br, 40);

    uint32_t total = 0, trans[4] = {0}, nz[4] = {0};
    int16_t prev[4] = {0}, raw12[4][12] = {{0}};
    uint64_t sumSq[4] = {0};
    bool gotFirst = false;

    for (int blk = 0; blk < 25; ++blk) {
        if (i2s_channel_read(s_rxChan, buf, sizeof(buf), &br, 50) == ESP_OK && br >= 8) {
            size_t frames = br / 8;
            for (size_t i = 0; i < frames; ++i) {
                for (int s = 0; s < 4; ++s) {
                    int16_t v = buf[4 * i + s];
                    if (total > 0 && v != prev[s]) trans[s]++;
                    if (v != 0) nz[s]++;
                    if (!gotFirst && i < 12) raw12[s][i] = v;
                    prev[s] = v;
                    sumSq[s] += (int64_t)v * v;
                }
                total++;
            }
            gotFirst = true;
        }
    }

    const char *names[4] = {"S0(MIC1)", "S1(MIC3)", "S2(MIC2)", "S3(MIC4)"};
    for (int s = 0; s < 4; ++s) {
        float rate = total ? (16000.0f * trans[s] / total) : 0.0f;
        uint16_t rms = total ? (uint16_t)sqrtf((float)sumSq[s] / total) : 0;
        Serial.printf("[MICDIAG] %s | trans=%5.0f/s nz=%4u/%4u rms=%4u | raw[0..11]:",
                      names[s], rate, (unsigned)nz[s], (unsigned)total, (unsigned)rms);
        for (int i = 0; i < 12; ++i) Serial.printf(" %d", (int)raw12[s][i]);
        Serial.println();
    }
    setEs7210Active(false);
    Serial.println("[MICDIAG] Done.");
}

bool AudioCodec::begin() {
    if (_initialized) return true;

    pinMode(PIN_AUDIO_PA_CTRL, OUTPUT);
    digitalWrite(PIN_AUDIO_PA_CTRL, LOW); // Keep amp muted until playing

    // Allocate 45s 16kHz 16-bit mono PCM buffer in PSRAM (~1.44 MB)
    _maxSamples = (size_t)AUDIO_SAMPLE_RATE * AUDIO_MAX_RECORD_SEC;
    _pcmBuf = (int16_t *)heap_caps_malloc(_maxSamples * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!_pcmBuf) {
        Serial.println("[AUDIO] WARNING: PSRAM alloc failed, falling back to 10s buffer");
        _maxSamples = (size_t)AUDIO_SAMPLE_RATE * 10;
        _pcmBuf = (int16_t *)malloc(_maxSamples * sizeof(int16_t));
    } else {
        Serial.printf("[AUDIO] Allocated %u KB PSRAM recording buffer (%ds max)\n",
                      (unsigned)((_maxSamples * 2) / 1024), AUDIO_MAX_RECORD_SEC);
    }

    if (!initI2s()) return false;
    _es8311Ok = initEs8311();
    _es7210Ok = initEs7210();
    _initialized = true;
    return (_es8311Ok || _es7210Ok);
}

void AudioCodec::end() {
    stopTts();
    stopRecording();
    setSpeakerEnabled(false);
    if (_es7210Ok) setEs7210Active(false);
    if (_es8311Ok) {
        i2cWrite(I2C_ADDR_ES8311, 0x32, 0x00);
        i2cWrite(I2C_ADDR_ES8311, 0x12, 0x02);
        i2cWrite(I2C_ADDR_ES8311, 0x0E, 0xFF);
        i2cWrite(I2C_ADDR_ES8311, 0x00, 0x1F);
    }
    if (s_txChan) { i2s_channel_disable(s_txChan); i2s_del_channel(s_txChan); s_txChan = nullptr; }
    if (s_rxChan) { i2s_channel_disable(s_rxChan); i2s_del_channel(s_rxChan); s_rxChan = nullptr; }
    _initialized = false;
}

void AudioCodec::setSpeakerEnabled(bool enable) {
    digitalWrite(PIN_AUDIO_PA_CTRL, enable ? HIGH : LOW);
}

void AudioCodec::setEs8311Mute(bool mute) {
    if (!_es8311Ok) return;
    i2cWrite(I2C_ADDR_ES8311, 0x31, mute ? 0x60 : 0x00);
}

void AudioCodec::writeSilenceMs(uint16_t ms) {
    if (!s_txChan) return;
    int16_t zeros[256] = {0}; // 128 stereo frames = 8ms at 16kHz
    size_t chunks = (ms + 7) / 8;
    size_t written = 0;
    for (size_t i = 0; i < chunks; ++i) {
        i2s_channel_write(s_txChan, zeros, sizeof(zeros), &written, 100);
    }
}

void AudioCodec::playPcmMono16k(const int16_t *samples, size_t sampleCount) {
    if (!_initialized || !_es8311Ok || !s_txChan || !samples || sampleCount == 0) return;

    writeSilenceMs(24);
    setEs8311Mute(false);
    setSpeakerEnabled(true);
    writeSilenceMs(24);

    int16_t stereoChunk[512]; // 256 stereo frames
    size_t idx = 0;
    while (idx < sampleCount) {
        size_t n = min((size_t)256, sampleCount - idx);
        for (size_t i = 0; i < n; ++i) {
            stereoChunk[2 * i]     = samples[idx + i];
            stereoChunk[2 * i + 1] = samples[idx + i];
        }
        size_t written = 0;
        i2s_channel_write(s_txChan, stereoChunk, n * 4, &written, 200);
        idx += n;
    }

    // Drain full DMA pipeline (~128ms) with clean silence before muting PA
    writeSilenceMs(150);
    setEs8311Mute(true);
    setSpeakerEnabled(false);
}

void AudioCodec::playBellNote(float freqHz, uint16_t durationMs, float amplitude, float decayRate) {
    if (!_initialized || !_es8311Ok || !s_txChan) return;
    size_t total = ((size_t)AUDIO_SAMPLE_RATE * durationMs) / 1000;
    int16_t stereoChunk[256]; // 128 stereo frames
    const float w1 = 2.0f * 3.14159265f * freqHz / (float)AUDIO_SAMPLE_RATE;
    const float w2 = w1 * 2.0f;
    const float w3 = w1 * 3.0f;
    const size_t attackSamples = 80; // 5ms soft attack (zero click)
    const size_t tailSamples = 160;  // 10ms tail fade to exact zero

    size_t pos = 0;
    while (pos < total) {
        size_t n = min((size_t)128, total - pos);
        for (size_t i = 0; i < n; ++i) {
            size_t t = pos + i;
            float sec = (float)t / (float)AUDIO_SAMPLE_RATE;
            float env = expf(-decayRate * sec);
            if (t < attackSamples) {
                env *= (float)t / (float)attackSamples;
            }
            if (t > total - tailSamples) {
                env *= (float)(total - t) / (float)tailSamples;
            }
            // Warm bell harmonics: fundamental + shimmering 2nd & subtle 3rd overtone
            float wave = 0.72f * sinf(w1 * (float)t)
                       + 0.22f * sinf(w2 * (float)t) * expf(-decayRate * 1.4f * sec)
                       + 0.06f * sinf(w3 * (float)t) * expf(-decayRate * 2.5f * sec);
            int16_t v = (int16_t)(wave * amplitude * env * 18000.0f);
            stereoChunk[2 * i]     = v;
            stereoChunk[2 * i + 1] = v;
        }
        size_t written = 0;
        i2s_channel_write(s_txChan, stereoChunk, n * 4, &written, 200);
        pos += n;
    }
}

void AudioCodec::playChime(ChimeType type) {
    if (!_initialized || !_es8311Ok) return;
    stopTts();

    // Pre-fill silence -> unmute DAC -> enable PA -> silence settle (100% pop/static-free!)
    writeSilenceMs(24);
    setEs8311Mute(false);
    setSpeakerEnabled(true);
    writeSilenceMs(30);

    switch (type) {
        case ChimeType::WAKE:
            // Warm single crystal bell "噹~" (C6)
            playBellNote(1046.50f, 420, 0.85f, 4.5f);
            break;
        case ChimeType::LISTEN_START:
            // Bright crisp single bell "叮~" (E6)
            playBellNote(1318.51f, 300, 0.85f, 5.5f);
            break;
        case ChimeType::LISTEN_STOP:
            // Soft warm closing bell "咚~" (G5)
            playBellNote(783.99f, 260, 0.80f, 6.0f);
            break;
        case ChimeType::REPLY_READY:
            // Cozy double bell "叮~ 噹~" (G5 -> C6)
            playBellNote(783.99f, 160, 0.80f, 5.5f);
            playBellNote(1046.50f, 460, 0.90f, 4.0f);
            break;
        case ChimeType::ERROR_TONE:
            // Gentle muted low bell (E5 -> C5)
            playBellNote(659.25f, 160, 0.75f, 6.5f);
            playBellNote(523.25f, 280, 0.75f, 5.5f);
            break;
    }

    // Drain entire I2S DMA buffer (~128ms) before muting DAC and shutting PA off
    writeSilenceMs(150);
    setEs8311Mute(true);
    setSpeakerEnabled(false);
}

void AudioCodec::ttsTaskEntry(void *arg) {
    ((AudioCodec *)arg)->ttsTaskLoop();
    vTaskDelete(nullptr);
}

void AudioCodec::ttsTaskLoop() {
    mp3dec_t *dec = (mp3dec_t *)heap_caps_malloc(sizeof(mp3dec_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    int16_t *pcm = (int16_t *)heap_caps_malloc(MINIMP3_MAX_SAMPLES_PER_FRAME * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!dec || !pcm || !_ttsMp3Buf || _ttsMp3Len == 0) {
        if (dec) heap_caps_free(dec);
        if (pcm) heap_caps_free(pcm);
        if (_ttsMp3Buf) { heap_caps_free(_ttsMp3Buf); _ttsMp3Buf = nullptr; }
        _ttsMp3Len = 0;
        _ttsPlaying = false;
        _ttsTaskHandle = nullptr;
        return;
    }

    mp3dec_init(dec);
    Serial.printf("[TTS] Starting MP3 playback (%u B)...\n", (unsigned)_ttsMp3Len);

    // Pop-free speaker ramp-up
    writeSilenceMs(24);
    setEs8311Mute(false);
    setSpeakerEnabled(true);
    writeSilenceMs(24);

    size_t offset = 0;
    int16_t stereoChunk[256]; // 128 stereo frames
    bool loggedInfo = false;

    while (!_ttsStopRequested && offset < _ttsMp3Len) {
        mp3dec_frame_info_t info = {};
        int samples = mp3dec_decode_frame(dec, _ttsMp3Buf + offset, (int)(_ttsMp3Len - offset), pcm, &info);
        if (info.frame_bytes <= 0) {
            break;
        }
        offset += (size_t)info.frame_bytes;
        if (samples <= 0) continue;

        if (!loggedInfo) {
            loggedInfo = true;
            Serial.printf("[TTS] MP3 stream: %d Hz, %d ch, %d kbps\n", info.hz, info.channels, info.bitrate_kbps);
        }

        int ch = (info.channels >= 2) ? 2 : 1;
        // Convert to 16kHz stereo output (fast path when info.hz == 16000; linear resample otherwise)
        if (info.hz == AUDIO_SAMPLE_RATE || info.hz <= 0) {
            int idx = 0;
            while (idx < samples && !_ttsStopRequested) {
                int n = min(128, samples - idx);
                for (int i = 0; i < n; ++i) {
                    int16_t v = (ch == 2) ? (int16_t)(((int32_t)pcm[2 * (idx + i)] + pcm[2 * (idx + i) + 1]) / 2)
                                          : pcm[idx + i];
                    stereoChunk[2 * i]     = v;
                    stereoChunk[2 * i + 1] = v;
                }
                size_t written = 0;
                i2s_channel_write(s_txChan, stereoChunk, (size_t)n * 4, &written, 100);
                idx += n;
            }
        } else {
            double ratio = (double)info.hz / (double)AUDIO_SAMPLE_RATE;
            int outCount = (int)((double)samples / ratio);
            int idx = 0;
            while (idx < outCount && !_ttsStopRequested) {
                int n = min(128, outCount - idx);
                for (int i = 0; i < n; ++i) {
                    double srcPos = (double)(idx + i) * ratio;
                    int s0 = min((int)srcPos, samples - 1);
                    int s1 = min(s0 + 1, samples - 1);
                    float frac = (float)(srcPos - (double)s0);
                    int16_t v0 = (ch == 2) ? pcm[2 * s0] : pcm[s0];
                    int16_t v1 = (ch == 2) ? pcm[2 * s1] : pcm[s1];
                    int16_t v = (int16_t)((float)v0 + ((float)v1 - (float)v0) * frac);
                    stereoChunk[2 * i]     = v;
                    stereoChunk[2 * i + 1] = v;
                }
                size_t written = 0;
                i2s_channel_write(s_txChan, stereoChunk, (size_t)n * 4, &written, 100);
                idx += n;
            }
        }
    }

    // Pop-free silence drain & speaker mute
    writeSilenceMs(120);
    setEs8311Mute(true);
    setSpeakerEnabled(false);

    heap_caps_free(dec);
    heap_caps_free(pcm);
    if (_ttsMp3Buf) {
        heap_caps_free(_ttsMp3Buf);
        _ttsMp3Buf = nullptr;
    }
    _ttsMp3Len = 0;
    Serial.printf("[TTS] Playback %s\n", _ttsStopRequested ? "stopped by user" : "finished");
    _ttsPlaying = false;
    _ttsTaskHandle = nullptr;
}

bool AudioCodec::startTtsMp3(uint8_t *mp3Buf, size_t mp3Len) {
    if (!_initialized || !_es8311Ok || !s_txChan || !mp3Buf || mp3Len == 0) {
        if (mp3Buf) heap_caps_free(mp3Buf);
        return false;
    }
    stopTts();
    _ttsMp3Buf = mp3Buf;
    _ttsMp3Len = mp3Len;
    _ttsStopRequested = false;
    _ttsPlaying = true;
    // minimp3 allocates mp3dec_scratch_t (~16KB) on stack inside mp3dec_decode_frame() -> give 32KB stack!
    xTaskCreatePinnedToCore(ttsTaskEntry, "muse_tts", 32768, this, 3, &_ttsTaskHandle, 0);
    return true;
}

void AudioCodec::stopTts() {
    if (!_ttsPlaying && _ttsTaskHandle == nullptr) {
        if (_ttsMp3Buf) { heap_caps_free(_ttsMp3Buf); _ttsMp3Buf = nullptr; _ttsMp3Len = 0; }
        return;
    }
    _ttsStopRequested = true;
    uint32_t t0 = millis();
    while ((_ttsPlaying || _ttsTaskHandle != nullptr) && (millis() - t0 < 400)) {
        delay(5);
    }
}

void AudioCodec::recTaskEntry(void *arg) {
    ((AudioCodec *)arg)->recTaskLoop();
    vTaskDelete(nullptr);
}

void AudioCodec::recTaskLoop() {
    int16_t tdmBuf[640]; // 160 TDM 4-slot frames = 10ms @ 16kHz
    while (_recording) {
        size_t bytesRead = 0;
        esp_err_t err = i2s_channel_read(s_rxChan, tdmBuf, sizeof(tdmBuf), &bytesRead, 100);
        if (err != ESP_OK || bytesRead < 8) {
            continue;
        }

        uint32_t now = millis();
        uint32_t elapsedMs = now - _recStartMs;
        size_t frames = bytesRead / 8; // 4 slots * 2 bytes
        uint64_t sumSq = 0;
        int16_t peakAbs = 0;

        for (size_t i = 0; i < frames; ++i) {
            if (_recordedSamples >= _maxSamples) break;
            // TDM slot 0 = MIC1 (primary onboard mic per XiaoZhi BSP)
            float raw = (float)tdmBuf[4 * i];
            float hp = raw - _dcPrevIn + 0.995f * _dcPrevOut;
            _dcPrevIn  = raw;
            _dcPrevOut = hp;

            hp *= 4.0f;
            if (hp > 32767.0f) hp = 32767.0f;
            if (hp < -32768.0f) hp = -32768.0f;
            int16_t sample = (int16_t)hp;

            _pcmBuf[_recordedSamples++] = sample;
            int64_t sq = (int64_t)sample * (int64_t)sample;
            sumSq += (uint64_t)sq;
            _totalSumSq += (uint64_t)sq;
            int16_t a = abs(sample);
            if (a > peakAbs) peakAbs = a;
            if (a > _maxPeak) _maxPeak = a;
        }

        uint16_t rms = (frames > 0) ? (uint16_t)sqrtf((float)sumSq / (float)frames) : 0;
        _liveRms = rms;
        if (rms > _maxRms) _maxRms = rms;

        if (elapsedMs < 300) {
            _noiseSum += rms;
            _noiseCount++;
            if (_noiseCount > 0) _noiseFloor = (uint16_t)(_noiseSum / _noiseCount);
            continue;
        }

        uint16_t dynThresh = max((uint16_t)AUDIO_VAD_RMS_THRESHOLD,
                                 (uint16_t)min((uint32_t)4000, (uint32_t)_noiseFloor * 18 / 10 + 120));

        if (rms >= dynThresh) {
            _speechStreak++;
            if (_speechStreak >= 3) {
                _speechDetected = true;
                _lastSpeechMs = now;
            }
        } else {
            _speechStreak = 0;
        }

        if (now - _lastRmsLogMs >= 500) {
            _lastRmsLogMs = now;
            Serial.printf("[AUDIO] t=%ums rms=%u peak=%d floor=%u thr=%u speech=%d samples=%u\n",
                          (unsigned)elapsedMs, (unsigned)rms, (int)peakAbs,
                          (unsigned)_noiseFloor, (unsigned)dynThresh,
                          _speechDetected ? 1 : 0, (unsigned)_recordedSamples);
        }

        if (_recordedSamples >= _maxSamples) {
            Serial.println("[AUDIO] Max recording duration reached (45s)");
            _autoStopped = true;
            _recording = false;
            break;
        }
        if (_speechDetected && (now - _lastSpeechMs >= AUDIO_SILENCE_STOP_MS) && (elapsedMs >= 1600)) {
            Serial.printf("[AUDIO] Silence auto-stop after %ums\n", (unsigned)elapsedMs);
            _autoStopped = true;
            _recording = false;
            break;
        }
        if (!_speechDetected && (elapsedMs >= AUDIO_PRE_SPEECH_TIMEOUT_MS)) {
            Serial.println("[AUDIO] No speech timeout");
            _autoStopped = true;
            _recording = false;
            break;
        }
    }
    _recTaskHandle = nullptr;
}

bool AudioCodec::startRecording() {
    if (!_initialized || !_pcmBuf || !s_rxChan) return false;
    stopTts();
    stopRecording();
    setSpeakerEnabled(false);
    setEs7210Active(true);
    delay(180);

    // Drain stale DMA + turn-on transient samples (~160ms)
    int16_t discard[640];
    size_t br = 0;
    for (int i = 0; i < 8; ++i) {
        i2s_channel_read(s_rxChan, discard, sizeof(discard), &br, 30);
    }

    _recordedSamples = 0;
    _recStartMs      = millis();
    _lastSpeechMs    = _recStartMs;
    _speechDetected  = false;
    _autoStopped     = false;
    _liveRms         = 0;
    _speechStreak    = 0;
    _noiseSum        = 0;
    _noiseCount      = 0;
    _noiseFloor      = 250;
    _lastRmsLogMs    = _recStartMs;
    _totalSumSq      = 0;
    _maxRms          = 0;
    _maxPeak         = 0;
    _dcPrevIn        = 0.0f;
    _dcPrevOut       = 0.0f;
    _recording       = true;

    // Dedicated high-priority audio capture task on Core 0 -> 0% dropped I2S DMA frames!
    xTaskCreatePinnedToCore(recTaskEntry, "muse_rec", 4096, this, 5, &_recTaskHandle, 0);
    Serial.println("[AUDIO] Recording started (16kHz mono 16-bit, dedicated FreeRTOS task)");
    return true;
}

bool AudioCodec::pollRecording(uint32_t &outElapsedMs, uint16_t &outRmsLevel, bool &outAutoStopped) {
    outElapsedMs = millis() - _recStartMs;
    outRmsLevel = _liveRms;
    outAutoStopped = _autoStopped;
    return _recording;
}

void AudioCodec::stopRecording() {
    bool wasActive = _recording || (_recTaskHandle != nullptr);
    _recording = false;
    uint32_t waitStart = millis();
    while (_recTaskHandle != nullptr && (millis() - waitStart < 300)) {
        delay(5);
    }
    if (!wasActive && !_autoStopped) return;
    _autoStopped = false;
    setEs7210Active(false);
    uint32_t durMs = getRecordedDurationMs();
    uint32_t wavBytes = 44 + (uint32_t)getRecordedBytes();
    uint16_t avgRms = (_recordedSamples > 0) ? (uint16_t)sqrtf((float)_totalSumSq / (float)_recordedSamples) : 0;
    Serial.printf("[REC_SUMMARY] duration=%.2fs | wav_bytes=%u B (%.1f KB) | rms_avg=%u | rms_max=%u | peak=%d | fmt=16kHz_16bit_mono\n",
                  durMs / 1000.0f, (unsigned)wavBytes, wavBytes / 1024.0f,
                  (unsigned)avgRms, (unsigned)_maxRms, (int)_maxPeak);
}

uint32_t AudioCodec::getRecordedDurationMs() const {
    return (uint32_t)((_recordedSamples * 1000ULL) / AUDIO_SAMPLE_RATE);
}

void AudioCodec::buildWavHeader(uint8_t h[44], uint32_t pcmBytes) {
    uint32_t fileSize = pcmBytes + 36;
    uint32_t byteRate = AUDIO_SAMPLE_RATE * 1 * 2; // 16kHz * mono * 16-bit
    uint16_t blockAlign = 2;
    uint16_t bitsPerSample = 16;

    memcpy(h + 0,  "RIFF", 4);
    memcpy(h + 4,  &fileSize, 4);
    memcpy(h + 8,  "WAVE", 4);
    memcpy(h + 12, "fmt ", 4);
    uint32_t subchunk1 = 16;
    uint16_t audioFmt  = 1; // PCM
    uint16_t channels  = 1;
    uint32_t sampleRate = AUDIO_SAMPLE_RATE;
    memcpy(h + 16, &subchunk1, 4);
    memcpy(h + 20, &audioFmt, 2);
    memcpy(h + 22, &channels, 2);
    memcpy(h + 24, &sampleRate, 4);
    memcpy(h + 28, &byteRate, 4);
    memcpy(h + 32, &blockAlign, 2);
    memcpy(h + 34, &bitsPerSample, 2);
    memcpy(h + 36, "data", 4);
    memcpy(h + 40, &pcmBytes, 4);
}
