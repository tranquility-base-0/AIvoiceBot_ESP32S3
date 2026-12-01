## 1. Repository Boundaries & Secrets Hygiene

1. **Active Development Targets:**
   - `xiaoEsp32s3vBot1/` — **Track A (Standalone Cloud Bot — Primary Active Target):** Direct ESP32-S3 pipeline (`INMP441` -> Deepgram Nova-3 `language=multi` WSS -> Groq `openai/gpt-oss-20b` HTTPS -> Deepgram Aura-2 TTS HTTPS -> `MAX98357A`), plus ST7789V2 Core-0 PSRAM display engine (`display_face.h/.cpp`, 7 faces, RB2140 Wayfarers, Space Suit, Info Screen, 8 screensavers), custom 8 MB LittleFS WAV/MP3 SFX (`sfx_player.h/.cpp`), zero-TLS SomaFM HTTP radio (`radio_player.h/.cpp`), `WiFiMulti` roaming, and low-credit alerts.
   - `xiaoEsp32s3vBot2/` — **Track B Firmware (Local LAN Audio Terminal — Postponed):** Zero-TLS, thin WebSocket PCM transceiver (`ws://<HOST_IP>:8765/ws/audio`). No on-chip HTTPS, JSON, or WAV parsing.
   - `host_bridge/` — **Track B Host Server (Python — Postponed):** Local FastAPI/WebSocket daemon running STT (`faster-whisper` or Deepgram proxy), **Groq LLM**, and **Kokoro-ONNX** (`24000 Hz` `s16le` PCM streaming) + optional DSP/glitch hooks.
2. **Secrets Hygiene:**
   - **NEVER** commit real Wi-Fi SSIDs/passwords, Deepgram keys, or Groq API keys.
   - Firmware projects must read credentials from `include/secrets.h` (git-ignored) and provide a committed `include/secrets.example.h`.
   - Python host code must read credentials from `host_bridge/.env` (git-ignored) and provide `host_bridge/.env.example`.

---

## 2. Target Hardware & Pinout Specification

* **Board:** Seeed Studio XIAO ESP32-S3 (`seeed_xiao_esp32s3`)
* **Memory & Partitions:** 8 MB Quad SPI Flash (`partitions_8mb_littlefs.csv`: 3 MB app + 4.875 MB LittleFS), 8 MB Octal PSRAM (`-DBOARD_HAS_PSRAM`, `board_build.arduino.memory_type = qio_opi`)
* **Audio Input (`I2S_NUM_0`):** `INMP441` MEMS Microphone (`16000 Hz`, 16-bit mono PCM derived from 32-bit I2S frame DC-centered & shifted `>> 13`)
* **Audio Output (`I2S_NUM_1`):** `MAX98357A` I2S Class-D Amplifier (`16000 Hz` Aura-2 TTS / `22050–44100 Hz` MP3 & SomaFM, 16-bit mono PCM; `2.8×` soft-limited speech gain, `0.65×` SomaFM music gain)
* **Display (`SPI2`, 40 MHz):** `1.69"` `240×280` ST7789V2 IPS TFT (landscape `280×240`, `offset_y = 20`, `invert = true`, PSRAM framebuffer sprite)

### Canonical Pin Mapping (Verified against `xiaoEsp32s3vBot1`)
| Bus | Peripheral | Signal | XIAO Pin | GPIO Pin | Direction |
| :--- | :--- | :--- | :---: | :--- | :--- |
| `I2S_NUM_0` | `INMP441` Mic | `SCK` (BCLK) | `D5` | `GPIO 6` | Output from ESP32 |
| `I2S_NUM_0` | `INMP441` Mic | `WS` (LRC) | `D4` | `GPIO 5` | Output from ESP32 |
| `I2S_NUM_0` | `INMP441` Mic | `SD` (DOUT) | `D3` | `GPIO 4` | Input to ESP32 (`L/R` -> GND) |
| `I2S_NUM_1` | `MAX98357A` Amp | `BCLK` | `D9` | `GPIO 8` | Output from ESP32 |
| `I2S_NUM_1` | `MAX98357A` Amp | `LRC` (WS) | `D8` | `GPIO 7` | Output from ESP32 |
| `I2S_NUM_1` | `MAX98357A` Amp | `DIN` | `D10` | `GPIO 9` | Output from ESP32 |
| `SPI2` | `ST7789V2` TFT | `CLK` (SCLK) | `D0` | `GPIO 1` | Output from ESP32 |
| `SPI2` | `ST7789V2` TFT | `MOSI` (DIN) | `D1` | `GPIO 2` | Output from ESP32 |
| `SPI2` | `ST7789V2` TFT | `RST` | `D2` | `GPIO 3` | Output from ESP32 |
| `SPI2` | `ST7789V2` TFT | `DC` | `D6` | `GPIO 43` | Output from ESP32 |
| `SPI2` | `ST7789V2` TFT | `CS` | `D7` | `GPIO 44` | Output from ESP32 |
| `GPIO` | Onboard `B` Button | `BOOT` | Onboard | `GPIO 0` | Input (`INPUT_PULLUP`) |

### Persona & Prompt Notes (`xiaoEsp32s3vBot1/` & `host_bridge/`)
* Two character personas are defined in `xiaoEsp32s3vBot1/src/main.cpp` (`SYSTEM_PROMPT`) and `host_bridge/personas/system_prompt.txt`:
  1. **TARS (Default):** Dry, witty, pragmatic exploration mission AI speaking in a concise 1–3 sentence monotone style optimized for audio links.
  2. **Max Headroom (Alternate / Glitch Persona):** Sarcastic, witty 1980s computer-generated TV host broadcasting live from Network 23 with voice buffer skips, phrase repeats, and digitized interjections (`*bzzzt*`, `*th-thump*`), paired with the optional `ENABLE_GLITCH_DSP` audio post-processor in `host_bridge/`.

---

## 3. Five Mandatory ESP32-S3 Audio & Memory Invariants

Every firmware modification in `xiaoEsp32s3vBot1/` and `xiaoEsp32s3vBot2/` **MUST** enforce these five rules:

### Invariant 1: 2-Byte PCM Sample Alignment (Carry-Byte Rule)
TCP streams, chunked HTTP responses (`WiFiClientSecure::read`), and WebSocket frames can return an **odd number of bytes** when packets split mid-sample. Passing an odd byte count to `i2s_write()` on a 16-bit (`int16_t`) I2S bus shifts every subsequent sample by 1 byte, turning audio into full-scale static.
* **Rule:** Always maintain a `uint8_t carryByte` and `bool hasCarry` across network reads. Prepend any carried byte to the next read buffer, and if `totalBytes` is odd (`totalBytes & 1`), hold back the final byte for the next iteration so `i2s_write()` only ever receives `totalBytes & ~1` (strictly even byte counts).

### Invariant 2: Stateful WAV `"data"` Subchunk Scanner (No 44-Byte Assumption)
Cloud TTS WAV responses frequently include `LIST`, `INFO`, or `fact` chunks, making headers 56–80+ bytes instead of 44 bytes, or set the `data` chunk length to `0xFFFFFFFF` for streaming WAVs.
* **Rule:** Never hardcode `stream->readBytes(header, 44)`. Use a state machine that scans incoming bytes with a 4-byte sliding window until it matches `0x64, 0x61, 0x74, 0x61` (`"data"`), reads/parses `fmt ` (`sampleRate`, `numChannels`, `bitsPerSample`) along the way, discards the 4 bytes immediately following `"data"` (chunk size), and only then transitions to `STREAMING_PCM`.

### Invariant 3: Complete HTTP Stream Consumption
During chunked HTTPS transfers, `stream->available()` often returns `0` temporarily while TCP packets are in flight even though the response is not finished.
* **Rule:** Loop while `http.connected() || stream->available() > 0`. Track an idle timeout (e.g., `2500 ms` with zero bytes received) rather than exiting the loop the first time `stream->available() == 0`.

### Invariant 4: Internal SRAM vs. Octal PSRAM Separation (`mbedTLS` Survival)
`mbedTLS` (used by `WiFiClientSecure` and `WebSocketsClient`) requires ~40 KB of **contiguous internal SRAM** per TLS handshake.
* **Rule 1:** Allocate all audio ring buffers, HTTP stream read buffers (`>= 2048` bytes), and large JSON buffers in **Octal PSRAM** via `ps_malloc()` or `heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)`.
* **Rule 2 (Track A):** Never run two active TLS sessions concurrently if internal heap drops below `80 KB`. Pause/disconnect the Deepgram WSS client before opening the Groq HTTPS connection, and reuse a single global `WiFiClientSecure` instance sequentially for Groq LLM and Groq TTS.

### Invariant 5: Half-Duplex Echo & Pop Prevention
* **Rule:** Stop/gate `I2S_NUM_0` mic capture before starting TTS playback on `I2S_NUM_1` so the bot never transcribes its own voice. When TTS playback ends, call `i2s_zero_dma_buffer(I2S_SPEAKER_PORT)` to prevent repeating DMA tail clicks, flush stale mic DMA frames on `I2S_NUM_0`, and then return to the `LISTENING` state.

---

## 4. Build, Verification & Tooling Commands

* **Compile Track A (Standalone Cloud):**
  ```bash
  pio run -d xiaoEsp32s3vBot1
  ```
* **Upload Track A LittleFS & Firmware (ALWAYS two separate invocations — never combine `-t upload -t uploadfs`):**
  ```bash
  pio run -d xiaoEsp32s3vBot1 -t uploadfs
  pio run -d xiaoEsp32s3vBot1 -t upload
  ```
* **Compile Track B (Local LAN Terminal):**
  ```bash
  pio run -d xiaoEsp32s3vBot2
  ```
* **Check Memory / Flash Usage:**
  Inspect the `RAM:` and `Flash:` summary emitted by `pio run` and ensure internal static RAM remains well below 50%.
* **Validate Python Host Bridge Syntax & Imports:**
  ```bash
  python3 -m py_compile host_bridge/bridge_server.py
  ```
