# AIvoiceBot ESP32-S3

**Status:** Track A (`xiaoEsp32s3vBot1`) live and hardware-verified on Seeed Studio XIAO ESP32-S3; Track B (`xiaoEsp32s3vBot2` + `host_bridge`) scaffolded for future local-LAN Kokoro-ONNX deployment.

AIvoiceBot is a standalone, battery-capable conversational voice assistant built around the **Seeed Studio XIAO ESP32-S3** (8 MB Quad SPI Flash, 8 MB Octal PSRAM) with dual I2S audio (`INMP441` mic + `MAX98357A` Class-D speaker amp) and a `1.69"` `240×280` **ST7789V2 IPS TFT** animated face display.

---

## Repository Architecture

### Active Development Tracks

1. **[`xiaoEsp32s3vBot1/`](xiaoEsp32s3vBot1/) — Track A (Standalone Cloud Bot — Active Primary Target):**
   - **End-to-End Voice Pipeline:** `INMP441` (`16 kHz` PCM) → **Deepgram Nova-3 Multilingual** (`language=multi`) WSS STT → **Groq `openai/gpt-oss-20b`** (`reasoning_effort=low`) HTTPS LLM → **Deepgram Aura-2** (`16 kHz` streaming WAV) HTTPS TTS → `MAX98357A` speaker (`2.8×` soft-limited speech gain, Core-0/Core-1 PSRAM ring buffer, `0` underruns).
   - **Bilingual English ↔ Spanish:** Automatic language detection + explicit voice toggles (*"Speak Spanish"* / *"Habla en inglés"*), UTF-8 accent normalization for crisp TFT captions, and dynamic Aura-2 voices (`aura-2-orion-en` / `aura-2-javier-es` default, `aura-2-amalthea-en` / `aura-2-celeste-es` for BMO, `aura-2-zeus-en` / `aura-2-sirio-es` for Jake the Dog).
   - **Animated ST7789V2 UI (`display_face.h/.cpp`):** Core-0 PSRAM framebuffer (~30 FPS) with audio-synced teleprompter captions, **7 faces** (TARS, Kawaii Cat, Bear/Beaver, SpongeBob, BMO, Jake the Dog, Capybara) with an expressive eye cycle (dots, `> <`, `^ ^`, serious rotated-`P`, pondering, shiny anime, intensely earnest), and stackable accessories — pixel-faithful **Ray-Ban Original Wayfarer RB2140** ([`wayfarer_sprite.h`](xiaoEsp32s3vBot1/src/wayfarer_sprite.h)) and transparent-visor **Space Suit / Helmet** ([`helmet_sprite.h`](xiaoEsp32s3vBot1/src/helmet_sprite.h)).
   - **Live Telemetry Info Screen & Credit Alerts:** Real NTP clock, 16 px `STT`/`LLM`/`TTS` status cards, 24-minute stacked spend chart, live Deepgram USD balance (via Admin key `billing:read`), live LLM awareness of remaining credits/quotas/burn rate/runway/local time, and pulsing visual + `chime_alert` + spoken verbal warnings (`<= $2.50` Deepgram, `<= 50` reqs/day Groq, plus 4× WSS rejection fallback).
   - **2-Minute Sleep Mode & 8 Randomized Screensavers:** Disconnects Deepgram WSS (`$0` idle STT spend), wakes offline via voice, clap, or onboard `B` button, and cycles randomly across Lightspeed Starfield, Auto-Pong, Space Invaders, Floating Geometry, Penrose P2 Kites & Darts, TRON Light Cycles, Auto-Asteroids, and Dancing Goose ([`goose_sprite.h`](xiaoEsp32s3vBot1/src/goose_sprite.h)).
   - **8 MB LittleFS Audio World (`sfx_player.h/.cpp`):** Custom [`partitions_8mb_littlefs.csv`](xiaoEsp32s3vBot1/partitions_8mb_littlefs.csv) (`3 MB` app + `4.875 MB` LittleFS) playing WAV and on-demand `libhelix` MP3 clips (`chime`, `chime_soft`, `chime_alert`, `r2d2`, `r2d2_excited`, `r2d2_nervous`, `imperial`, plus local user clips), with silent mouth animation during chimes.
   - **Zero-TLS SomaFM Internet Radio (`radio_player.h/.cpp`):** Streams **Underground 80s** (`/u80s-128-mp3`), **Bossa Beyond** (`/bossa-128-mp3`), and **Illinois Street Lounge** (`/illstreet-128-mp3` — *"elevator / department store / SpongeBob music"*) with live Icecast `StreamTitle` display, `0.65×` music gain, `$0` paused STT, and `B`-button / clap / double-clap / shout stop.
   - **Multi-SSID Wi-Fi Roaming (`WiFiMulti`):** Supports multiple 2.4 GHz networks (`WIFI_EXTRA_NETWORKS` / `WIFI_SSID_2..4`) with automatic reconnection on drop and sleep wake.
   - **Hardened Invariants:** Enforces all five ESP32-S3 audio/memory invariants (2-byte carry alignment, stateful WAV `"fmt "`/`"data"` scanner, complete HTTP consumption, Octal PSRAM separation with single-TLS sequencing, and half-duplex mic gating + DMA zeroing).

2. **[`xiaoEsp32s3vBot2/`](xiaoEsp32s3vBot2/) + [`host_bridge/`](host_bridge/) — Track B (Local LAN Audio Terminal + Host Bridge — Postponed / Ready for Later):**
   - **`xiaoEsp32s3vBot2/`:** Thin, zero-TLS WebSocket PCM transceiver (`ws://<BRIDGE_HOST>:8765/ws/audio`) for `16 kHz` mic upload and headerless `24 kHz` PCM playback.
   - **`host_bridge/`:** Python FastAPI WebSocket daemon (`bridge_server.py`) with pluggable STT (`faster-whisper` or Deepgram proxy), Groq LLM, sentence-streamed **Kokoro-ONNX** TTS (`24000 Hz` `s16le`), customizable personas ([`host_bridge/personas/system_prompt.txt`](host_bridge/personas/system_prompt.txt)), and optional Max Headroom glitch DSP (`ENABLE_GLITCH_DSP`).

---

## Hardware & Canonical Pinout

* **Board:** Seeed Studio XIAO ESP32-S3 (`seeed_xiao_esp32s3`, `board_build.arduino.memory_type = qio_opi`, `-DBOARD_HAS_PSRAM`, external U.FL Wi-Fi antenna)
* **Microphone (`I2S_NUM_0`):** `INMP441` MEMS Microphone (`16000 Hz`, 32-bit I2S frame DC-centered & shifted `>> 13` to 16-bit mono PCM, `VDD → 3V3`, `L/R → GND`)
* **Amplifier (`I2S_NUM_1`):** `MAX98357A` Class-D Amplifier (`VIN → 5V / VBUS`, `GAIN → GND` for `12 dB` or `100 kΩ → GND` for `15 dB`, `SD` floating)
* **Display (`SPI2`, 40 MHz):** `1.69"` `240×280` ST7789V2 IPS TFT (landscape `280×240`, `offset_y = 20`, `invert = true`, `VCC & BL → 3V3`)
* **Button:** Onboard `B` (`BOOT`, `GPIO 0`, `INPUT_PULLUP`) wakes from sleep, stops SomaFM radio, and interrupts long SFX clips
* **Optional Cordless Power:** Single 3.7V 18650 Li-Ion cell → **LX-LBC3.1** (IP5310) 5V boost/charger module (`5V OUT` → master toggle switch → XIAO `5V/VBUS` rail; `GND` → shared XIAO `GND`). Switch OFF before plugging USB-C into the XIAO.

| Bus | Peripheral | Signal | XIAO Pin | ESP32-S3 GPIO | Direction |
| :--- | :--- | :--- | :---: | :---: | :--- |
| `I2S_NUM_0` | `INMP441` Mic | `SCK` (BCLK) | `D5` | `GPIO 6` | Output from ESP32 |
| `I2S_NUM_0` | `INMP441` Mic | `WS` (LRC) | `D4` | `GPIO 5` | Output from ESP32 |
| `I2S_NUM_0` | `INMP441` Mic | `SD` (DOUT) | `D3` | `GPIO 4` | Input to ESP32 (`L/R → GND`) |
| `I2S_NUM_1` | `MAX98357A` Amp | `BCLK` | `D9` | `GPIO 8` | Output from ESP32 |
| `I2S_NUM_1` | `MAX98357A` Amp | `LRC` (WS) | `D8` | `GPIO 7` | Output from ESP32 |
| `I2S_NUM_1` | `MAX98357A` Amp | `DIN` | `D10` | `GPIO 9` | Output from ESP32 |
| `SPI2` | `ST7789V2` TFT | `CLK` (SCLK) | `D0` | `GPIO 1` | Output from ESP32 |
| `SPI2` | `ST7789V2` TFT | `MOSI` (DIN) | `D1` | `GPIO 2` | Output from ESP32 |
| `SPI2` | `ST7789V2` TFT | `RST` | `D2` | `GPIO 3` | Output from ESP32 |
| `SPI2` | `ST7789V2` TFT | `DC` | `D6` | `GPIO 43` | Output from ESP32 |
| `SPI2` | `ST7789V2` TFT | `CS` | `D7` | `GPIO 44` | Output from ESP32 |
| `GPIO` | Onboard `B` Button | `BOOT` | Onboard | `GPIO 0` | Input (`INPUT_PULLUP`) |

---

## Setup & Build Instructions

### 1. Credentials Hygiene
Never commit real Wi-Fi credentials or API keys.

* **Track A (`xiaoEsp32s3vBot1`):**
  ```bash
  cp xiaoEsp32s3vBot1/include/secrets.example.h xiaoEsp32s3vBot1/include/secrets.h
  ```
  Edit `xiaoEsp32s3vBot1/include/secrets.h` with `WIFI_SSID`, `WIFI_PASSWORD`, optional `WIFI_EXTRA_NETWORKS` (2.4 GHz), `DEEPGRAM_API_KEY` (use an **Admin** role key for live `$` balance telemetry & `$2.50` credit alerts), and `GROQ_API_KEY`.
* **Track B (`xiaoEsp32s3vBot2` & `host_bridge`):**
  ```bash
  cp xiaoEsp32s3vBot2/include/secrets.example.h xiaoEsp32s3vBot2/include/secrets.h
  cp host_bridge/.env.example host_bridge/.env
  ```

### 2. Building & Flashing Firmware (PlatformIO)

```bash
# Compile Track A (Standalone Cloud Bot)
pio run -d xiaoEsp32s3vBot1

# Upload Track A LittleFS audio clips (/data/sfx/*) — run as its OWN command!
pio run -d xiaoEsp32s3vBot1 -t uploadfs

# Upload Track A firmware
pio run -d xiaoEsp32s3vBot1 -t upload

# Compile Track B (Local LAN WebSocket Audio Terminal)
pio run -d xiaoEsp32s3vBot2
```

> **PlatformIO Note:** Never pass `-t upload -t uploadfs` in a single `pio run` invocation (SCons flashes `littlefs.bin` twice and skips `firmware.bin`). Always run `-t uploadfs` and `-t upload` as two separate commands.

### 3. Quick Voice Commands (Track A)
- **Faces:** *"Switch to Cat / Bear / Beaver / SpongeBob / BMO / Jake / Capybara / normal face"*
- **Accessories:** *"Put on your Wayfarers / space suit"*, *"Take off your space suit / shades"*
- **Radio:** *"Play 80s music"*, *"Play some Bossa Nova music"*, *"Play elevator / department store / SpongeBob music"* *(clap, shout, or press `B` to stop)*
- **Screensavers & Sleep:** *"Go to sleep"*, *"Jump to lightspeed"*, *"Play Pong"*, *"Space Invaders"*, *"Penrose tiling"*, *"TRON light cycles"*, *"Asteroids"*, *"Show the dancing goose"*
- **Stats & Telemetry:** *"Show info screen"*, *"Back to chat"*, *"How many credits do I have left?"*, *"What time is it?"*
- **Languages:** Speak naturally in English or Spanish, or say *"Speak Spanish"* / *"Habla en inglés"*

### 4. Running the Track B Python Host Bridge
```bash
cd host_bridge
python3 -m venv .venv
source .venv/bin/activate
pip install -r requirements.txt
uvicorn bridge_server:app --host 0.0.0.0 --port 8765
```
