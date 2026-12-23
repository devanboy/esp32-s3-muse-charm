# ESP32-S3 Muse Charm (`esp32-s3-muse-charm`)

A wearable, native dark-mode AI voice assistant badge built on the **Waveshare ESP32-S3-Touch-LCD-1.83** (`ESP32-S3R8`, 16MB Flash, 8MB OPI PSRAM, 240×284 IPS Touch, ES8311 DAC, ES7210 Dual-Mic ADC, AXP2101 PMIC, microSD).

Press to talk → 16kHz mono WAV uploaded over strict TLS → Home PC Relay (Whisper STT) → **Muse.ai** reply → `edge-tts` 16kHz mono MP3 → **Muse Charm** displays Traditional Chinese pages with a peeking fox avatar **and speaks the reply aloud** with an instant circular Mute button.

---

## System Architecture

```mermaid
flowchart LR
    Pin["ESP32-S3 Muse Charm (V2.1)\n240x284 IPS + ES7210 Mic + ES8311 Speaker"]
    Funnel["Tailscale Funnel HTTPS\n/pin/v1/* + /healthz"]
    Relay["Home PC Relay (:8788)\nWhisper STT + edge-tts MP3"]
    Muse["Muse.ai Agent\nDirect Thread + Persona Reply + Chatroom Sync"]

    Pin -->|"POST /pin/v1/utterances\n16kHz 16-bit mono WAV"| Funnel
    Funnel --> Relay
    Relay -->|"muse-mcp direct send\nTranscript"| Muse
    Muse -->|"Reply Text"| Relay
    Relay -->|"edge-tts 16kHz 24kbps MP3"| Funnel
    Funnel -->|"GET /pin/v1/requests/{id}\n+ /tts.mp3"| Pin
```

---

## Project Documentation (3-Part Structure)

| Part | Title | Owner | Status | Document |
| :--- | :--- | :--- | :--- | :--- |
| **Part 1** | **ESP32-S3 程式編寫、硬體驅動與燒錄** (Firmware & Flashing) | Laptop Antigravity | **Done (v2.2.1)** | [docs/01-firmware-and-flashing.md](docs/01-firmware-and-flashing.md) |
| **Part 2** | **家機通道轉傳、Whisper STT 與 TTS MP3** (Relay & Tunnel) | Home PC Hermes Agent | **Done (relay v1.2.1)** | [docs/02-relay-and-tunnel.md](docs/02-relay-and-tunnel.md) |
| **Part 3** | **Muse.ai 直連整合與人格回覆** (Muse.ai Integration) | Muse.ai | **Done** | [docs/03-muse-ai-integration.md](docs/03-muse-ai-integration.md) |

---

## Highlights (Firmware v2.2.1)
- **Native Dark-Mode Muse Charm UI**:
  - Full-screen `240×284` idle fox animation (12fps preloaded into PSRAM, SD unmounted after boot for low power).
  - Luminous glowing white **Microsoft JhengHei Bold (`msjhbd.ttc`, 16,712 TC glyphs)** status overlays with zero bottom bar.
  - Retina-smooth SDF anti-aliased **iPhone-style battery icon** symmetrically inset at top-right (with charging lightning bolt), matching the top-left Wi-Fi dot inside the rounded screen corners.
  - Pure-black reply page with peeking fox half-head (`reply_head.jpg`), left `1/3` page indicator, right Facebook-blue (`#1877F2`) circular Next (`▶▶`) / Return (`↩`) button, and an identical circular **Mute (`🔇`)** button directly above it while voice is playing.
- **Crystal-Clear Dual-Mic Recording & MP3 Voice Playback**:
  - Full-duplex I2S (`TX=STD 32-bit slot`, `RX=TDM 4×16-bit`, `BCLK=1.024 MHz`) driving ES8311 + ES7210 (`15,700+/s` transition density, 0% DMA drop via Core 0 FreeRTOS capture task).
  - Embedded public-domain `minimp3` decoder playing 16kHz mono 24kbps TTS MP3s in background with `<15ms` unconditional Mute stop.
- **Battery & Ultra-Low-Power Standby (v2.2.0)**:
  - Staggered boot power sequencing (Chime → SD Preload → Wi-Fi @ 15 dBm) preventing battery brownout reboots.
  - **True AXP2101 Hardware Power-Off (`AUTO_SLEEP_USE_AXP_POWEROFF = 1`)**: cuts all 3.3V rails (microSD, LCD, touch, audio codecs, IMU) to `0V` on 2-minute idle timeout or short-pressing the **PWR** button (~20 µA standby → weeks of battery instead of <1 day). Short-press **PWR** (~0.2s) to cold-boot wake in <1s; USB-C charging remains active while powered off.

---

## Quick Start (Part 1: Firmware & microSD)
1. Copy `firmware/secrets.example.h` → `firmware/secrets.h` and fill in your local Wi-Fi password & Relay Bearer token.
2. Generate SD card assets & Flash headers:
   ```powershell
   python tools/generate_assets.py
   ```
3. Copy `sd_card_ready/muse` to a **FAT32**-formatted microSD card (`tools/copy_to_sd.ps1 -DriveLetter D`).
4. Compile & flash to Waveshare ESP32-S3-Touch-LCD-1.83:
   ```powershell
   powershell -ExecutionPolicy Bypass -File tools/build_and_flash.ps1
   ```

See [docs/01-firmware-and-flashing.md](docs/01-firmware-and-flashing.md) for the complete hardware pinout, critical codec register fixes, and troubleshooting guide.
