# AGENTS.md — Multi-Agent Handoff & Security Protocol

This repository (`devanboy/esp32-s3-muse-charm`) is maintained collaboratively across **three specialized agents**:

| Part | Owner | Scope | Key Paths |
| :--- | :--- | :--- | :--- |
| **Part 1** | Laptop Antigravity Agent | ESP32-S3 firmware, V2.1 dark-mode UI, audio/MP3 TTS, SD assets, flashing | `firmware/`, `tools/`, `muse-pin-animation-black/pin-frames/`, `docs/01-firmware-and-flashing.md` |
| **Part 2** | Home PC Hermes Agent | Local Relay (`:8788`), Tailscale Funnel (`/pin/v1/*`), Whisper STT, `edge-tts` MP3 | `relay/`, `docs/02-relay-and-tunnel.md` |
| **Part 3** | Muse.ai Agent | Direct thread integration (Pin does NOT use mailbox; mailbox is Hermes-only), persona reply formatting, sub-chatroom sync | `muse/`, `docs/03-muse-ai-integration.md` |

## Security Redlines (MANDATORY FOR ALL AGENTS)
1. **NEVER commit secrets**: `firmware/secrets.h`, `device_token.txt`, `.env`, Wi-Fi passwords, Bearer tokens, or private API keys MUST stay out of Git history.
2. **Audit before every push**: Run `git status` and scan staged files for `pin-`, `sk-`, `gho_`, `WIFI_PASSWORD`, or `DEVICE_TOKEN` before `git commit` / `git push`.
3. **Strict TLS only**: Never use `setInsecure()` in ESP32 firmware; always verify against `firmware/tls_certs.h` (ISRG Root X1 + X2).
4. **Public repository hygiene**: This repo is **Public** — never commit personal Tailscale hostnames, private Wi-Fi SSIDs, private Muse.ai thread UUIDs, or personal tokens; always inject them via gitignored `firmware/secrets.h` or environment variables (`MUSE_PIN_THREAD_ID`, `PIN_STT_PROMPT`).
5. **Respect verified hardware pinouts**: Waveshare `ESP32-S3-Touch-LCD-1.83` pinouts and ES7210/ES8311/AXP2101 register fixes in `docs/01-firmware-and-flashing.md` are hardware-verified on live silicon — do not regress them!
