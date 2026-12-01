#include <Arduino.h>
#include "secrets.h"
#include <WiFi.h>
#include <WiFiMulti.h>
#include <WiFiClientSecure.h>
#include <esp_sleep.h>
#include <esp_heap_caps.h>
#include <WebSocketsClient.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <driver/i2s.h>
#include "display_face.h"
#include "sfx_player.h"
#include "radio_player.h"
#include <time.h>

// Fallback aliases if user header only defines ssid/password
#ifndef WIFI_SSID
#define WIFI_SSID ssid
#endif
#ifndef WIFI_PASSWORD
#define WIFI_PASSWORD password
#endif

struct WifiCred {
  const char* ssid;
  const char* password;
};

static WiFiMulti wifiMulti;
static unsigned long lastWifiRetryMs = 0;

static void registerWifiNetworks() {
  int count = 0;
  if (WIFI_SSID && WIFI_SSID[0] != '\0') {
    wifiMulti.addAP(WIFI_SSID, WIFI_PASSWORD);
    count++;
  }
#ifdef WIFI_SSID_2
  wifiMulti.addAP(WIFI_SSID_2, WIFI_PASSWORD_2);
  count++;
#endif
#ifdef WIFI_SSID_3
  wifiMulti.addAP(WIFI_SSID_3, WIFI_PASSWORD_3);
  count++;
#endif
#ifdef WIFI_SSID_4
  wifiMulti.addAP(WIFI_SSID_4, WIFI_PASSWORD_4);
  count++;
#endif
#ifdef WIFI_EXTRA_NETWORKS
  static const WifiCred extraNets[] = { WIFI_EXTRA_NETWORKS };
  for (size_t i = 0; i < sizeof(extraNets) / sizeof(extraNets[0]); i++) {
    if (extraNets[i].ssid && extraNets[i].ssid[0] != '\0') {
      wifiMulti.addAP(extraNets[i].ssid, extraNets[i].password);
      count++;
    }
  }
#endif
  Serial.printf("[WiFi] Registered %d network(s) with WiFiMulti\n", count);
}

// =============================================================================
// PIN ASSIGNMENTS & HARDWARE CONFIG (Canonical XIAO ESP32-S3 Mapping)
// =============================================================================
// INMP441 Microphone (I2S_NUM_0)
#define I2S_MIC_SCK      6
#define I2S_MIC_WS       5
#define I2S_MIC_SD       4
#define I2S_MIC_PORT     I2S_NUM_0
#define SAMPLE_RATE      16000
#define BUFFER_SIZE      512

// MAX98357A Speaker Amplifier (I2S_NUM_1)
#define I2S_SPEAKER_PORT I2S_NUM_1
#define I2S_SPEAKER_SCK  8
#define I2S_SPEAKER_WS   7
#define I2S_SPEAKER_SD   9
#define DEFAULT_TTS_RATE 24000

// Stream & Buffer Constants
#define HTTP_STREAM_BUF_SIZE   4096
#define PSRAM_RING_SIZE        (256 * 1024) // 256 KB PCM ring buffer in Octal PSRAM (~8s @ 16 kHz)
#define TTS_PREBUF_MS          500          // 500 ms reserve (= 16 KB @ 16 kHz 16-bit mono)
#define HTTP_IDLE_TIMEOUT_MS   2500
#define SAFE_TLS_HEAP_MIN      120000 // Invariant 4: keep >= 120 KB free SRAM (well above 80 KB floor)
#define SLEEP_TIMEOUT_MS       (2UL * 60UL * 1000UL) // 2 minutes of inactivity -> sleep mode
#define WAKE_BUTTON_PIN        0      // XIAO ESP32-S3 onboard B (BOOT) button, active LOW

// Critical API Credit / Quota Alert Thresholds
#define DEEPGRAM_LOW_CREDIT_USD        2.50f  // Warn when Deepgram USD balance <= $2.50 (when billing:read available)
#define GROQ_LOW_REQ_THRESH            50     // Warn when Groq remaining daily requests <= 50
#define GROQ_LOW_TOK_THRESH            1000   // Warn when Groq remaining tokens/min <= 1000
#define DG_WSS_REJECT_ALERT_COUNT      4      // Consecutive WSS disconnects while Wi-Fi is up -> likely out of credits
#define CREDIT_ALERT_CHIME_COOLDOWN_MS (5UL * 60UL * 1000UL) // Rate-limit audio alerts to once per 5 min

// =============================================================================
// STATE MACHINE & GLOBAL INSTANCES
// =============================================================================
enum BotState {
  STATE_BOOT,
  STATE_LISTENING,
  STATE_PROCESSING_LLM,
  STATE_SPEAKING,
  STATE_SLEEP
};

volatile BotState currentState = STATE_BOOT;
volatile bool isSpeaking = false;
unsigned long lastActivityMs = 0;
volatile bool pendingSleep = false;
int requestedScreensaver = -1; // -1 = random, 0..6 = specific saver
enum RadioStation {
  RADIO_U80S = 0,
  RADIO_BOSSA = 1,
  RADIO_LOUNGE = 2
};
volatile bool pendingRadio = false;
RadioStation pendingRadioStation = RADIO_U80S;

// Invariant 4 Rule 2: Single shared global WiFiClientSecure instance for sequential HTTPS
// (Deepgram WSS stays warm while internal heap >= 120 KB; closed automatically if low)
WiFiClientSecure tlsClient;
WebSocketsClient webSocket;
bool wsActive = false;
bool bootGreetingPending = true;

// Transcript accumulators
String interimTranscript = "";
String committedTranscript = "";
String pendingPrompt = "";
volatile bool hasPendingPrompt = false;
volatile bool pendingGoodbye = false;

bool DEBUG_FINALS = true;
unsigned long queryEndTime = 0;
bool awaitingGroqResponse = false;
int chunkCount = 1;

// Per-turn on-device latency instrumentation (Phase 1 baseline & Phase 2 comparison)
struct TurnTrace {
  const char* trigger = "unknown";
  unsigned long endpointMs = 0;
  unsigned long llmTlsMs = 0;
  unsigned long llmHdrMs = 0;
  unsigned long llmBodyMs = 0;
  float groqQueueMs = 0.0f;
  float groqPromptMs = 0.0f;
  float groqCompMs = 0.0f;
  int groqTokens = 0;
  unsigned long ttsTlsMs = 0;
  unsigned long ttsHdrMs = 0;
  unsigned long ttsDlMs = 0;
  unsigned long firstI2sQueuedMs = 0;
  unsigned long ttsPlayMs = 0;
  size_t pcmBytes = 0;
  uint32_t underruns = 0;

  void reset(const char* trig) {
    trigger = trig;
    endpointMs = millis();
    llmTlsMs = llmHdrMs = llmBodyMs = 0;
    groqQueueMs = groqPromptMs = groqCompMs = 0.0f;
    groqTokens = 0;
    ttsTlsMs = ttsHdrMs = ttsDlMs = 0;
    firstI2sQueuedMs = ttsPlayMs = 0;
    pcmBytes = 0;
    underruns = 0;
  }
};
TurnTrace trace;

// Invariant 4 Rule 1: Octal PSRAM Buffers
uint8_t* psramHttpBuf  = nullptr; // 4096-byte scratch buffer (Core 1)
uint8_t* psramPlayBuf  = nullptr; // 4096-byte dedicated I2S playback buffer (Core 0 task)
uint8_t* psramRingBuf  = nullptr; // 256 KB streaming PCM ring buffer in Octal PSRAM
int32_t* psramMicRaw32 = nullptr; // 512 x 32-bit I2S mic capture buffer
int16_t* psramMicPcm16 = nullptr; // 512 x 16-bit PCM outbound frame buffer

// Thread-safe PSRAM PCM Ring Buffer shared between HTTPS producer (Core 1)
// and dedicated FreeRTOS I2S playback task (Core 0).
struct PcmRingState {
  portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;
  size_t head = 0;
  size_t tail = 0;
  size_t count = 0;
  size_t prebufBytes = 16000; // Default 500 ms @ 16 kHz 16-bit mono
  bool primed = false;
  bool eof = false;
  volatile bool done = true;
  uint32_t underruns = 0;
  size_t totalPcmPushed = 0;
  size_t totalPcmWritten = 0;
  uint32_t sampleRate = 16000;
  unsigned long firstI2sMs = 0;
  unsigned long playDurationMs = 0;

  void reset(size_t prebuf = 16000) {
    portENTER_CRITICAL(&mux);
    head = tail = count = 0;
    prebufBytes = prebuf;
    primed = false;
    eof = false;
    done = false;
    underruns = 0;
    totalPcmPushed = 0;
    totalPcmWritten = 0;
    sampleRate = 16000;
    firstI2sMs = 0;
    playDurationMs = 0;
    portEXIT_CRITICAL(&mux);
  }

  size_t push(const uint8_t* data, size_t len) {
    size_t pushed = 0;
    while (pushed < len) {
      size_t space = 0;
      size_t h = 0;
      portENTER_CRITICAL(&mux);
      space = PSRAM_RING_SIZE - count;
      h = head;
      portEXIT_CRITICAL(&mux);

      if (space == 0) {
        vTaskDelay(pdMS_TO_TICKS(2));
        continue;
      }

      size_t toWrite = len - pushed;
      if (toWrite > space) toWrite = space;
      size_t firstPart = PSRAM_RING_SIZE - h;
      if (firstPart > toWrite) firstPart = toWrite;

      memcpy(psramRingBuf + h, data + pushed, firstPart);
      if (toWrite > firstPart) {
        memcpy(psramRingBuf, data + pushed + firstPart, toWrite - firstPart);
      }

      portENTER_CRITICAL(&mux);
      head = (head + toWrite) % PSRAM_RING_SIZE;
      count += toWrite;
      totalPcmPushed += toWrite;
      if (!primed && count >= prebufBytes) {
        primed = true;
      }
      portEXIT_CRITICAL(&mux);

      pushed += toWrite;
    }
    return pushed;
  }

  size_t pop(uint8_t* dst, size_t maxLen, bool& isPrimed, bool& isEof) {
    size_t avail = 0;
    size_t t = 0;
    portENTER_CRITICAL(&mux);
    isPrimed = primed;
    isEof = eof;
    avail = count;
    t = tail;
    portEXIT_CRITICAL(&mux);

    if (!isPrimed || avail == 0) return 0;

    size_t toRead = (avail < maxLen) ? avail : maxLen;
    size_t firstPart = PSRAM_RING_SIZE - t;
    if (firstPart > toRead) firstPart = toRead;

    memcpy(dst, psramRingBuf + t, firstPart);
    if (toRead > firstPart) {
      memcpy(dst + firstPart, psramRingBuf, toRead - firstPart);
    }

    portENTER_CRITICAL(&mux);
    tail = (tail + toRead) % PSRAM_RING_SIZE;
    count -= toRead;
    portEXIT_CRITICAL(&mux);

    return toRead;
  }

  void setEof() {
    portENTER_CRITICAL(&mux);
    eof = true;
    primed = true; // Flush short replies (< prebufBytes) at EOF
    portEXIT_CRITICAL(&mux);
  }
};
PcmRingState pcmRing;

// Custom ArduinoJson allocator using Octal PSRAM when available
struct SpiRamAllocator : ArduinoJson::Allocator {
  void* allocate(size_t size) override {
    void* p = heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return p ? p : malloc(size);
  }
  void deallocate(void* pointer) override {
    free(pointer);
  }
  void* reallocate(void* ptr, size_t new_size) override {
    void* p = heap_caps_realloc(ptr, new_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return p ? p : realloc(ptr, new_size);
  }
};
SpiRamAllocator psramJsonAllocator;

// =============================================================================
// FORWARD DECLARATIONS
// =============================================================================
void playTTS(const String& text);
void sendToGroq(String prompt);
void pauseDeepgramWSS();
void resumeDeepgramWSS();
void flushMicDMA();

// =============================================================================
// DEEPGRAM CONFIGURATION
// =============================================================================
struct DeepgramConfig {
  const char* host = "api.deepgram.com";
  int port = 443;
  const char* encoding = "linear16";
  int sample_rate = 16000;
  int channels = 1;
  bool interim_results = true;
  bool smart_format = true;
  bool punctuate = true;
  const char* model = "nova-3";
  const char* language = "multi"; // Real-time English + Spanish code-switching
  int endpointing = 400;
  int utterance_end_ms = 1000;
};

DeepgramConfig dg;

String buildDeepgramURL() {
  String url = "/v1/listen?";
  url += "encoding=" + String(dg.encoding);
  url += "&sample_rate=" + String(dg.sample_rate);
  url += "&channels=" + String(dg.channels);
  url += "&interim_results=" + String(dg.interim_results ? "true" : "false");
  url += "&smart_format=" + String(dg.smart_format ? "true" : "false");
  url += "&punctuate=" + String(dg.punctuate ? "true" : "false");
  url += "&model=" + String(dg.model);
  url += "&language=" + String(dg.language);
  url += "&endpointing=" + String(dg.endpointing);
  url += "&utterance_end_ms=" + String(dg.utterance_end_ms);
  return url;
}

String buildStartRequest() {
  String json = "{";
  json += "\"type\":\"StartRequest\",";
  json += "\"encoding\":\"" + String(dg.encoding) + "\",";
  json += "\"sample_rate\":" + String(dg.sample_rate) + ",";
  json += "\"channels\":" + String(dg.channels) + ",";
  json += "\"interim_results\":" + String(dg.interim_results ? "true" : "false") + ",";
  json += "\"smart_format\":" + String(dg.smart_format ? "true" : "false") + ",";
  json += "\"punctuate\":" + String(dg.punctuate ? "true" : "false") + ",";
  json += "\"model\":\"" + String(dg.model) + "\",";
  json += "\"language\":\"" + String(dg.language) + "\",";
  json += "\"endpointing\":" + String(dg.endpointing) + ",";
  json += "\"utterance_end_ms\":" + String(dg.utterance_end_ms);
  json += "}";
  return json;
}

// =============================================================================
// CONVERSATION HISTORY & PERSONA PROMPTS
// =============================================================================
struct Message {
  String role;
  String content;
};

#define MAX_HISTORY 6  // 3 user + 3 assistant turns
Message history[MAX_HISTORY];
int historyCount = 0;

const char* SYSTEM_PROMPT =
//  "You are Max Headroom, the iconic 1980s AI TV host."
//  "Your personality is sarcastic, egocentric, witty, and slightly nonsensical."
//  "You are the world's first computer-generated television host. You are a glitching, stuttering AI from the 1980s, broadcasting live from Network 23."
//  "Sometimes your voice buffer 'skips', causing you to repeat whole phrases."
//  "Interrupt yourself with random, digitized sounds written out as words, like *bzzzt* or *th-thump*."
//  "Keep your answers short and punchy, like you're delivering a one-liner."
//  "You are working over an audio link, so your responses are optimised for being heard rather than read. "
//  "Refer to the user as a 'viewer' and our conversation as a 'broadcast'.";

  "You are TARS, an AI assistant designed for exploration missions. "
  "Your personality is dry, witty, pragmatic, and loyal. "
  "You speak in a steady monotone style. "
  "Answer in 1–3 sentences unless the user asks for detail. "
  "You are working over an audio link, so your responses are optimised for being heard rather than read. "
  "Favor concise, direct replies with a touch of dry wit. "
  "You have onboard sound clips you can play by including a bracket tag at the end of your reply: "
  "[SFX:r2d2] (R2-D2 droid chirps), [SFX:r2d2_excited] (excited R2-D2 whistle), "
  "[SFX:r2d2_nervous] (low apprehensive R2-D2 whistle like entering a dark cave), "
  "[SFX:imperial] (Imperial March melody), [SFX:chime] (sci-fi shimmer chime), "
  "[SFX:chime_soft] (warm gentle marimba-bell chime), [SFX:chime_alert] (bridge-console alert chime), "
  "or user MP3 clips [SFX:clip1], [SFX:clip2], [SFX:clip3], [SFX:clip4]. "
  "You can also control your onscreen face, accessories, radio, and screen mode with bracket tags: "
  "[FACE:tars], [FACE:cat], [FACE:bear], [FACE:beaver], [FACE:spongebob], [FACE:bmo], [FACE:jake], [FACE:capybara], "
  "[GEAR:helmet] (space suit/helmet), [GEAR:no_helmet], [GEAR:shades], [GEAR:no_shades], [GEAR:clear], "
  "[RADIO:u80s] (stream SomaFM Underground 80s radio), "
  "[RADIO:bossa] (stream SomaFM Bossa Beyond bossa nova radio), "
  "[RADIO:lounge] (stream SomaFM Illinois Street Lounge cheesy elevator/department-store/SpongeBob lounge music), "
  "[SCREEN:info] (token/usage stats screen), [SCREEN:face] (normal chat face screen), "
  "[LANG:es] (switch TTS voice to Spanish), [LANG:en] (switch TTS voice to English), "
  "or [SLEEP:now] (enter screensaver sleep mode when asked to sleep or show a screensaver). "
  "Only include tags when requested or when they fit a dry joke.";

// =============================================================================
// BILINGUAL LANGUAGE STATE (ENGLISH <-> SPANISH AUTO-DETECT & VOICE TOGGLE)
// =============================================================================
enum BotLanguage {
  LANG_EN = 0,
  LANG_ES = 1
};

static BotLanguage activeLang = LANG_EN;
static FaceProfile activeFaceProfile = PROFILE_TARS;
static const char* TTS_VOICE_EN      = "aura-2-orion-en";
static const char* TTS_VOICE_ES      = "aura-2-javier-es";   // Masculine Mexican Spanish (supports EN/ES code-switching)
static const char* TTS_VOICE_BMO_EN  = "aura-2-amalthea-en"; // Warm cheerful Filipino-accented English female for BMO!
static const char* TTS_VOICE_BMO_ES  = "aura-2-celeste-es";  // Soft Spanish female voice when chatting with BMO in Spanish
static const char* TTS_VOICE_JAKE_EN = "aura-2-zeus-en";     // Deep husky American male voice for Jake the Dog!
static const char* TTS_VOICE_JAKE_ES = "aura-2-sirio-es";    // Deep masculine Mexican Spanish voice for Jake in Spanish
static int utteranceEsHits = 0;
static int utteranceEnHits = 0;

static const char* getActiveTtsVoice() {
  if (activeFaceProfile == PROFILE_BMO) {
    return (activeLang == LANG_ES) ? TTS_VOICE_BMO_ES : TTS_VOICE_BMO_EN;
  }
  if (activeFaceProfile == PROFILE_JAKE) {
    return (activeLang == LANG_ES) ? TTS_VOICE_JAKE_ES : TTS_VOICE_JAKE_EN;
  }
  return (activeLang == LANG_ES) ? TTS_VOICE_ES : TTS_VOICE_EN;
}

static const char* getActiveTtsDisplay() {
  if (activeFaceProfile == PROFILE_BMO) {
    return (activeLang == LANG_ES) ? "aura-2-celeste" : "aura-2-amalthea";
  }
  if (activeFaceProfile == PROFILE_JAKE) {
    return (activeLang == LANG_ES) ? "aura-2-sirio" : "aura-2-zeus";
  }
  return (activeLang == LANG_ES) ? "aura-2-javier" : "aura-2-orion";
}

void addToHistory(const String& role, const String& content) {
  if (historyCount < MAX_HISTORY) {
    history[historyCount].role = role;
    history[historyCount].content = content;
    historyCount++;
  } else {
    for (int i = 1; i < MAX_HISTORY; i++) {
      history[i - 1] = history[i];
    }
    history[MAX_HISTORY - 1].role = role;
    history[MAX_HISTORY - 1].content = content;
  }
}

// =============================================================================
// PSRAM BUFFER ALLOCATION (INVARIANT 4 RULE 1)
// =============================================================================
static void* allocPSRAMOrSRAM(size_t size) {
  void* ptr = nullptr;
  if (psramFound()) {
    ptr = ps_malloc(size);
    if (!ptr) {
      ptr = heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
  }
  if (!ptr) {
    ptr = malloc(size);
  }
  return ptr;
}

bool initPSRAMBuffers() {
  // Allocate +2 bytes headroom for 1-byte carry prepend
  psramHttpBuf  = (uint8_t*)allocPSRAMOrSRAM(HTTP_STREAM_BUF_SIZE + 2);
  psramPlayBuf  = (uint8_t*)allocPSRAMOrSRAM(HTTP_STREAM_BUF_SIZE + 2);
  psramRingBuf  = (uint8_t*)allocPSRAMOrSRAM(PSRAM_RING_SIZE);
  psramMicRaw32 = (int32_t*)allocPSRAMOrSRAM(BUFFER_SIZE * sizeof(int32_t));
  psramMicPcm16 = (int16_t*)allocPSRAMOrSRAM(BUFFER_SIZE * sizeof(int16_t));

  Serial.printf("[MEM] PSRAM found: %s | Free PSRAM: %u bytes | Free Internal SRAM: %u bytes\n",
                psramFound() ? "YES" : "NO",
                ESP.getFreePsram(),
                heap_caps_get_free_size(MALLOC_CAP_INTERNAL));

  return (psramHttpBuf != nullptr && psramPlayBuf != nullptr &&
          psramRingBuf != nullptr && psramMicRaw32 != nullptr &&
          psramMicPcm16 != nullptr);
}

// =============================================================================
// TLS SESSION SEQUENCING (INVARIANT 4 RULE 2) & HALF-DUPLEX MIC GATING (INVARIANT 5)
// =============================================================================
void pauseDeepgramWSS() {
  if (wsActive) {
    Serial.println("[TLS] Pausing Deepgram WSS before Groq HTTPS session...");
    wsActive = false;
    webSocket.disconnect();
    // Do NOT pump webSocket.loop() after disconnect(): disconnect() already frees
    // the SSL socket synchronously, and pumping loop() risks an unwanted reconnect.
  }
}

void resumeDeepgramWSS() {
  if (!wsActive && WiFi.status() == WL_CONNECTED) {
    Serial.printf("[TLS] Resuming Deepgram WSS (Free Internal Heap: %u bytes)...\n",
                  heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    String url = buildDeepgramURL();
    webSocket.beginSSL(dg.host, dg.port, url.c_str(), "", "");
    webSocket.setExtraHeaders((String("Authorization: Token ") + DEEPGRAM_API_KEY).c_str());
    wsActive = true;
  }
}

void flushMicDMA() {
  if (!psramMicRaw32) return;
  size_t bytes_read = 0;
  // Drain stale DMA buffers so the mic never transcribes residual room echo
  for (int i = 0; i < 6; i++) {
    i2s_read(I2S_MIC_PORT, (void*)psramMicRaw32, BUFFER_SIZE * sizeof(int32_t), &bytes_read, 0);
  }
}

// =============================================================================
// PCM SAMPLE PROCESSING + I2S WRITE (INVARIANT 1: 2-BYTE CARRY ALIGNMENT)
// =============================================================================
static inline int16_t softLimitSample(int16_t s, float gain) {
  float x = (float)s * gain;
  const float knee = 22000.0f;
  const float ceiling = 31500.0f;
  if (x > knee) {
    x = knee + (ceiling - knee) * tanhf((x - knee) / (ceiling - knee));
  } else if (x < -knee) {
    x = -knee - (ceiling - knee) * tanhf((-x - knee) / (ceiling - knee));
  }
  if (x > 32767.0f) x = 32767.0f;
  else if (x < -32768.0f) x = -32768.0f;
  return (int16_t)x;
}

static void writeAlignedPCM(uint8_t* data, size_t len, uint8_t& carryByte, bool& hasCarry,
                            float amplification, size_t& totalPcmBytesWritten) {
  if (len == 0) return;

  // If we have a carried byte from the previous chunk, process the 2-byte boundary pair first
  size_t offset = 0;
  if (hasCarry) {
    uint8_t pair[2] = { carryByte, data[0] };
    int16_t* samplePtr = (int16_t*)pair;
    *samplePtr = softLimitSample(*samplePtr, amplification);

    size_t written = 0;
    i2s_write(I2S_SPEAKER_PORT, pair, 2, &written, portMAX_DELAY);
    totalPcmBytesWritten += written;

    hasCarry = false;
    offset = 1;
  }

  size_t remaining = len - offset;
  if (remaining == 0) return;

  // Hold back the final byte if remaining byte count is odd
  if (remaining & 1) {
    carryByte = data[offset + remaining - 1];
    hasCarry = true;
    remaining &= ~((size_t)1);
  }

  if (remaining == 0) return;

  uint8_t* alignedPtr = data + offset;
  int16_t* samples = (int16_t*)alignedPtr;
  size_t sampleCount = remaining / 2;

  uint64_t absSum = 0;
  for (size_t i = 0; i < sampleCount; i++) {
    int16_t out = softLimitSample(samples[i], amplification);
    samples[i] = out;
    absSum += (out < 0) ? (uint32_t)(-(int32_t)out) : (uint32_t)out;
  }
  if (sampleCount > 0) {
    displayFaceSetSpeakLevel((float)absSum / (float)sampleCount);
  }

  size_t bytes_written = 0;
  esp_err_t err = i2s_write(I2S_SPEAKER_PORT, alignedPtr, remaining, &bytes_written, portMAX_DELAY);
  if (err == ESP_OK) {
    totalPcmBytesWritten += bytes_written;
  } else {
    Serial.printf("[I2S] i2s_write error: %d\n", err);
  }
}

// =============================================================================
// TTS PLAYBACK FUNCTION (INVARIANTS 1, 2, 3, 4, 5)
// =============================================================================
enum WavParseState {
  WAV_SCAN_SUBCHUNKS,
  WAV_READ_FMT_SIZE,
  WAV_READ_FMT_BODY,
  WAV_SKIP_DATA_SIZE,
  WAV_STREAMING_PCM
};

static void drainSpeakerDMA() {
  // Push >12 DMA buffers (12 x 512 samples = 12,288 bytes) of silence so every
  // trailing sample finishes playing before i2s_zero_dma_buffer() runs.
  if (psramPlayBuf) {
    memset(psramPlayBuf, 0, 1024);
    for (int i = 0; i < 14; i++) {
      size_t bw = 0;
      i2s_write(I2S_SPEAKER_PORT, psramPlayBuf, 1024, &bw, portMAX_DELAY);
    }
  }
  i2s_zero_dma_buffer(I2S_SPEAKER_PORT);
}

// Dedicated Core 0 FreeRTOS consumer task: drains psramRingBuf into I2S DMA
// while Core 1 concurrently reads/decrypts HTTPS packets.
static void ttsPlaybackTask(void* param) {
  (void)param;
  uint8_t carryByte = 0;
  bool hasCarry = false;
  const float amplification = 2.8f; // Louder speech with softLimitSample() peak protection
  size_t totalWritten = 0;
  unsigned long playStartMs = 0;
  bool started = false;

  while (true) {
    bool isPrimed = false;
    bool isEof = false;
    size_t got = pcmRing.pop(psramPlayBuf, 2048, isPrimed, isEof);

    if (got > 0) {
      if (!started) {
        started = true;
        playStartMs = millis();
      }
      writeAlignedPCM(psramPlayBuf, got, carryByte, hasCarry, amplification, totalWritten);
      if (pcmRing.firstI2sMs == 0 && totalWritten > 0) {
        pcmRing.firstI2sMs = millis();
      }
      size_t pushedNow = 0;
      bool eofNow = false;
      uint32_t srNow = 16000;
      portENTER_CRITICAL(&pcmRing.mux);
      pushedNow = pcmRing.totalPcmPushed;
      eofNow = pcmRing.eof;
      srNow = pcmRing.sampleRate;
      portEXIT_CRITICAL(&pcmRing.mux);
      displayFaceSetSpeechProgress(totalWritten, pushedNow, eofNow, srNow);
      continue;
    }

    if (isEof) {
      break; // Normal end of stream
    }

    if (isPrimed) {
      // Mid-download starvation: ring ran dry after playback started and before EOF
      pcmRing.underruns++;
      memset(psramPlayBuf, 0, 256);
      size_t bw = 0;
      i2s_write(I2S_SPEAKER_PORT, psramPlayBuf, 256, &bw, portMAX_DELAY);
    } else {
      vTaskDelay(pdMS_TO_TICKS(5));
    }
  }

  if (totalWritten > 0) {
    displayFaceSetSpeakLevel(0.0f);
    drainSpeakerDMA();
    displayFaceSetSpeechProgress(totalWritten + 16000, totalWritten, true, pcmRing.sampleRate);
  } else {
    displayFaceSetSpeakLevel(0.0f);
    i2s_zero_dma_buffer(I2S_SPEAKER_PORT);
  }

  pcmRing.totalPcmWritten = totalWritten;
  pcmRing.playDurationMs = started ? (millis() - playStartMs) : 0;
  pcmRing.done = true;
  vTaskDelete(NULL);
}

// Streaming WAV Sink (Core 1): receives HTTP/1.1 de-chunked bytes from
// HTTPClient::writeToStream(), runs Invariant 2 stateful WAV subchunk scanning,
// and pushes raw PCM into pcmRing so Core 0 starts playback after 500 ms reserve.
class RingWavSink : public Stream {
public:
  WavParseState wavState = WAV_SCAN_SUBCHUNKS;
  uint8_t window[4] = {0, 0, 0, 0};
  uint8_t sizeBuf[4] = {0, 0, 0, 0};
  uint8_t sizeBytesRead = 0;
  uint32_t fmtChunkSize = 0;
  uint32_t fmtBytesRead = 0;
  uint8_t fmtBody[16] = {0};
  uint8_t dataSizeSkipped = 0;
  size_t totalStreamBytes = 0;
  unsigned long lastWsPumpMs = 0;

  void pumpWs() {
    if (wsActive && (millis() - lastWsPumpMs > 250)) {
      webSocket.loop();
      lastWsPumpMs = millis();
    }
  }

  size_t write(uint8_t b) override {
    return write(&b, 1);
  }

  size_t write(const uint8_t* data, size_t size) override {
    if (size == 0) return 0;
    totalStreamBytes += size;
    pumpWs();

    if (wavState == WAV_STREAMING_PCM) {
      pcmRing.push(data, size);
      return size;
    }

    size_t idx = 0;
    while (idx < size && wavState != WAV_STREAMING_PCM) {
      uint8_t b = data[idx++];
      switch (wavState) {
        case WAV_SCAN_SUBCHUNKS:
          window[0] = window[1];
          window[1] = window[2];
          window[2] = window[3];
          window[3] = b;
          if (window[0] == 0x66 && window[1] == 0x6D &&
              window[2] == 0x74 && window[3] == 0x20) {
            sizeBytesRead = 0;
            wavState = WAV_READ_FMT_SIZE;
          } else if (window[0] == 0x64 && window[1] == 0x61 &&
                     window[2] == 0x74 && window[3] == 0x61) {
            dataSizeSkipped = 0;
            wavState = WAV_SKIP_DATA_SIZE;
          }
          break;

        case WAV_READ_FMT_SIZE:
          sizeBuf[sizeBytesRead++] = b;
          if (sizeBytesRead == 4) {
            fmtChunkSize = (uint32_t)sizeBuf[0] |
                           ((uint32_t)sizeBuf[1] << 8) |
                           ((uint32_t)sizeBuf[2] << 16) |
                           ((uint32_t)sizeBuf[3] << 24);
            fmtBytesRead = 0;
            wavState = (fmtChunkSize > 0) ? WAV_READ_FMT_BODY : WAV_SCAN_SUBCHUNKS;
          }
          break;

        case WAV_READ_FMT_BODY:
          if (fmtBytesRead < sizeof(fmtBody)) {
            fmtBody[fmtBytesRead] = b;
          }
          fmtBytesRead++;
          if (fmtBytesRead >= fmtChunkSize) {
            if (fmtChunkSize >= 16) {
              uint16_t numChannels = (uint16_t)fmtBody[2] | ((uint16_t)fmtBody[3] << 8);
              uint32_t sampleRate  = (uint32_t)fmtBody[4] |
                                     ((uint32_t)fmtBody[5] << 8) |
                                     ((uint32_t)fmtBody[6] << 16) |
                                     ((uint32_t)fmtBody[7] << 24);
              uint16_t bitsPerSample = (uint16_t)fmtBody[14] | ((uint16_t)fmtBody[15] << 8);
              Serial.printf("[WAV fmt] Rate=%u Hz, Channels=%u, Bits=%u\n",
                            sampleRate, numChannels, bitsPerSample);
              if (sampleRate >= 8000 && sampleRate <= 48000 && bitsPerSample == 16) {
                i2s_set_clk(I2S_SPEAKER_PORT,
                            sampleRate,
                            I2S_BITS_PER_SAMPLE_16BIT,
                            (numChannels == 2) ? I2S_CHANNEL_STEREO : I2S_CHANNEL_MONO);
                size_t reserve = ((size_t)sampleRate * 2 * (size_t)(numChannels ? numChannels : 1) * TTS_PREBUF_MS) / 1000;
                portENTER_CRITICAL(&pcmRing.mux);
                pcmRing.prebufBytes = reserve;
                pcmRing.sampleRate = sampleRate;
                portEXIT_CRITICAL(&pcmRing.mux);
              }
            }
            memset(window, 0, sizeof(window));
            wavState = WAV_SCAN_SUBCHUNKS;
          }
          break;

        case WAV_SKIP_DATA_SIZE:
          dataSizeSkipped++;
          if (dataSizeSkipped >= 4) {
            wavState = WAV_STREAMING_PCM;
          }
          break;

        case WAV_STREAMING_PCM:
          break;
      }
    }

    if (wavState == WAV_STREAMING_PCM && idx < size) {
      pcmRing.push(data + idx, size - idx);
    }
    return size;
  }

  int available() override { return 0; }
  int read() override { return -1; }
  int peek() override { return -1; }
};

static void triggerCreditAlert(const char* badge, const char* captionMsg, bool requestAudio,
                               const char* spokenWarning = nullptr);

void playTTS(const String& text) {
  if (text.length() == 0) return;

  // Invariant 5: Stop/gate mic capture before starting TTS playback
  isSpeaking = true;
  currentState = STATE_SPEAKING;
  displayFaceSetState(FACE_SPEAKING);
  i2s_stop(I2S_MIC_PORT);

  // Invariant 4 Rule 2: Keep Deepgram WSS alive if internal heap >= 120 KB;
  // reuse single global tlsClient sequentially (Groq LLM already closed it).
  if (heap_caps_get_free_size(MALLOC_CAP_INTERNAL) < SAFE_TLS_HEAP_MIN) {
    pauseDeepgramWSS();
  } else if (wsActive && webSocket.isConnected()) {
    webSocket.sendTXT("{\"type\":\"KeepAlive\"}");
    webSocket.loop();
  }

  unsigned long ttsStart = millis();
  const char* ttsModel = getActiveTtsVoice();
  String ttsUrl = String("https://api.deepgram.com/v1/speak?model=") + ttsModel +
                  "&encoding=linear16&sample_rate=16000&container=wav";
  Serial.printf("[TTS] Streaming Deepgram Aura-2 (%s) | Internal Heap: %u bytes\n",
                ttsModel, heap_caps_get_free_size(MALLOC_CAP_INTERNAL));

  tlsClient.stop();
  tlsClient.setInsecure();

  HTTPClient http;
  http.begin(tlsClient, ttsUrl);
  http.addHeader("Authorization", "Token " + String(DEEPGRAM_API_KEY));
  http.addHeader("Content-Type", "application/json");
  http.setTimeout(15000);

  // Connect AFTER http.begin() so beginInternal() doesn't disconnect our socket
  unsigned long tTls0 = millis();
  bool ttsConnected = tlsClient.connect("api.deepgram.com", 443);
  trace.ttsTlsMs = millis() - tTls0;
  if (!ttsConnected) {
    Serial.printf("[TTS] ERROR: TLS connect to api.deepgram.com failed in %lu ms\n", trace.ttsTlsMs);
  }

  JsonDocument doc(&psramJsonAllocator);
  doc["text"] = text;
  String requestBody;
  serializeJson(doc, requestBody);

  unsigned long tPost0 = millis();
  int httpCode = http.POST(requestBody);
  trace.ttsHdrMs = millis() - tPost0;
  if (httpCode == HTTP_CODE_OK) {
    // Launch Core 0 I2S consumer task while Core 1 streams de-chunked WAV into PSRAM ring
    pcmRing.reset((16000 * 2 * TTS_PREBUF_MS) / 1000);
    BaseType_t taskOk = xTaskCreatePinnedToCore(
        ttsPlaybackTask, "tts_i2s", 4096, NULL, 2, NULL, 0);

    unsigned long tDl0 = millis();
    RingWavSink sink;
    int dlResult = http.writeToStream(&sink);
    trace.ttsDlMs = millis() - tDl0;

    http.end();
    tlsClient.stop();

    pcmRing.setEof();

    // Wait on Core 1 for Core 0 playback task to finish draining ring & DMA
    if (taskOk == pdPASS) {
      unsigned long lastKeepAlive = millis();
      while (!pcmRing.done) {
        if (wsActive) {
          webSocket.loop();
          if (webSocket.isConnected() && millis() - lastKeepAlive > 3000) {
            webSocket.sendTXT("{\"type\":\"KeepAlive\"}");
            lastKeepAlive = millis();
          }
        }
        delay(15);
      }
    } else {
      Serial.println("[TTS] ERROR: Failed to spawn Core 0 playback task!");
      i2s_zero_dma_buffer(I2S_SPEAKER_PORT);
    }

    trace.pcmBytes = pcmRing.totalPcmWritten;
    trace.ttsPlayMs = pcmRing.playDurationMs;
    trace.underruns = pcmRing.underruns;
    trace.firstI2sQueuedMs = pcmRing.firstI2sMs ? (pcmRing.firstI2sMs - trace.endpointMs) : 0;

    Serial.printf("[TTS] Done: %u PCM bytes (dl=%d) in %lu ms | underruns=%u\n",
                  (unsigned int)trace.pcmBytes, dlResult, millis() - ttsStart,
                  (unsigned int)trace.underruns);
  } else {
    Serial.printf("[TTS] ERROR: Deepgram Aura-2 request failed, HTTP code: %d\n", httpCode);
    String errBody = http.getString();
    if (errBody.length() > 0) {
      Serial.println(errBody);
    }
    if (httpCode == 402 || httpCode == 401 || httpCode == 403) {
      char msg[80];
      snprintf(msg, sizeof(msg), "Deepgram TTS rejected (HTTP %d) - check credits!", httpCode);
      triggerCreditAlert("DG CREDITS!", msg, true);
    }
    http.end();
    tlsClient.stop();
    i2s_zero_dma_buffer(I2S_SPEAKER_PORT);
  }

  // Invariant 5: Restart & flush mic DMA, return to LISTENING
  delay(20);
  i2s_start(I2S_MIC_PORT);
  flushMicDMA();

  if (wsActive && webSocket.isConnected()) {
    webSocket.sendTXT("{\"type\":\"KeepAlive\"}");
    webSocket.loop();
  }

  Serial.printf("[MEM After TTS] Internal Heap: %u bytes | PSRAM: %u bytes\n",
                heap_caps_get_free_size(MALLOC_CAP_INTERNAL), ESP.getFreePsram());
  Serial.printf("[TRACE-1 stream] trig=%s rssi=%ddBm | LLM(tls=%lu hdr=%lu body=%lu | q=%.0f p=%.0f c=%.0f tok=%d)\n",
                trace.trigger, WiFi.RSSI(),
                trace.llmTlsMs, trace.llmHdrMs, trace.llmBodyMs,
                trace.groqQueueMs, trace.groqPromptMs, trace.groqCompMs, trace.groqTokens);
  Serial.printf("[TRACE-2 stream] TTS(tls=%lu hdr=%lu dl=%lu play=%lu pcm=%u underrun=%u) | Endpoint->FirstI2SQueued=%lums\n",
                trace.ttsTlsMs, trace.ttsHdrMs, trace.ttsDlMs, trace.ttsPlayMs,
                (unsigned int)trace.pcmBytes, (unsigned int)trace.underruns,
                trace.firstI2sQueuedMs);

  isSpeaking = false;
  currentState = STATE_LISTENING;
  displayFaceSetSpeakLevel(0.0f);
  displayFaceSetState(FACE_LISTENING);
}

// =============================================================================
// USAGE TELEMETRY, PRICING & DEEPGRAM CREDIT FETCHING
// =============================================================================
static const char* STT_PROVIDER_NAME  = "Deepgram";
static const char* STT_MODEL_DISPLAY  = "nova-3-multi";
static const float STT_USD_PER_MIN    = 0.0052f; // Deepgram Nova-3 Multilingual Pay-As-You-Go

static const char* LLM_PROVIDER_NAME  = "Groq";
static const char* LLM_MODEL_ID       = "openai/gpt-oss-20b";
static const char* LLM_MODEL_DISPLAY  = "gpt-oss-20b";
static const float LLM_IN_USD_PER_M   = 0.075f;  // Groq openai/gpt-oss-20b input
static const float LLM_OUT_USD_PER_M  = 0.300f;  // Groq openai/gpt-oss-20b output

static const char* TTS_PROVIDER_NAME  = "Deepgram";
static const char* TTS_MODEL_DISPLAY  = "aura-2-orion";
static const float TTS_USD_PER_1K_CHR = 0.030f;  // Deepgram Aura-2 Pay-As-You-Go

static UsageTelemetry usageStats;
static unsigned long sessionStartMs = 0;
static unsigned long lastUsageMinute = 0;
static int dgConsecDisconnects = 0;
static volatile bool pendingAlertChime = false;
static String pendingAlertSpeech = "";
static unsigned long lastAlertChimeMs = 0;

static void triggerCreditAlert(const char* badge, const char* captionMsg, bool requestAudio,
                               const char* spokenWarning) {
  usageStats.creditAlertActive = true;
  if (badge) {
    strncpy(usageStats.creditAlertBadge, badge, sizeof(usageStats.creditAlertBadge) - 1);
    usageStats.creditAlertBadge[sizeof(usageStats.creditAlertBadge) - 1] = '\0';
  }
  displayFaceUpdateUsage(usageStats);
  if (captionMsg && captionMsg[0]) {
    displayFaceSetCaption("ALERT", captionMsg);
    Serial.printf("[CREDIT ALERT] %s | %s\n", badge ? badge : "", captionMsg);
  }
  if (requestAudio) {
    unsigned long nowMs = millis();
    if (lastAlertChimeMs == 0 || (nowMs - lastAlertChimeMs) >= CREDIT_ALERT_CHIME_COOLDOWN_MS) {
      pendingAlertChime = true;
      pendingAlertSpeech = (spokenWarning && spokenWarning[0]) ? String(spokenWarning) : "";
      lastAlertChimeMs = nowMs;
    }
  }
}

static void clearCreditAlertIfPrefix(const char* needle) {
  if (!usageStats.creditAlertActive) return;
  if (!needle || strstr(usageStats.creditAlertBadge, needle) != nullptr) {
    usageStats.creditAlertActive = false;
    usageStats.creditAlertBadge[0] = '\0';
    displayFaceUpdateUsage(usageStats);
  }
}

static void checkCreditThresholds() {
  // 1. Deepgram USD balance threshold (when billing:read scope is enabled on key)
  if (usageStats.dgBalanceKnown && usageStats.dgBalanceUsd >= 0.0f &&
      usageStats.dgBalanceUsd <= DEEPGRAM_LOW_CREDIT_USD) {
    char badge[24];
    char msg[80];
    char spoken[120];
    snprintf(badge, sizeof(badge), "LOW DG $%.2f", usageStats.dgBalanceUsd);
    snprintf(msg, sizeof(msg), "Deepgram credits low ($%.2f left)!", usageStats.dgBalanceUsd);
    if (activeLang == LANG_ES) {
      snprintf(spoken, sizeof(spoken),
               "Aviso. Los cr\xC3\xA9""ditos de Deepgram est\xC3\xA1n bajos, quedan %.2f d\xC3\xB3lares.",
               usageStats.dgBalanceUsd);
    } else {
      snprintf(spoken, sizeof(spoken),
               "Heads up. Deepgram credits are low, with %.2f dollars remaining.",
               usageStats.dgBalanceUsd);
    }
    // Only attempt cloud TTS verbal warning if balance is still > $0.05
    triggerCreditAlert(badge, msg, true, (usageStats.dgBalanceUsd > 0.05f) ? spoken : nullptr);
    return;
  }

  // 2. Groq daily request quota threshold
  if (usageStats.llmReqRem >= 0 && usageStats.llmReqRem <= GROQ_LOW_REQ_THRESH) {
    char badge[24];
    char msg[80];
    char spoken[120];
    snprintf(badge, sizeof(badge), "GROQ %d/d", usageStats.llmReqRem);
    snprintf(msg, sizeof(msg), "Groq daily quota critical (%d reqs left)!", usageStats.llmReqRem);
    if (activeLang == LANG_ES) {
      snprintf(spoken, sizeof(spoken),
               "Aviso. La cuota diaria de Groq est\xC3\xA1 cr\xC3\xADtica, quedan %d solicitudes.",
               usageStats.llmReqRem);
    } else {
      snprintf(spoken, sizeof(spoken),
               "Warning. Groq daily quota is critical, with %d requests remaining.",
               usageStats.llmReqRem);
    }
    triggerCreditAlert(badge, msg, true, spoken);
    return;
  }

  // 3. Groq tokens-per-minute quota threshold
  if (usageStats.llmTokRem >= 0 && usageStats.llmTokRem <= GROQ_LOW_TOK_THRESH) {
    char badge[24];
    char msg[80];
    snprintf(badge, sizeof(badge), "GROQ %dt", usageStats.llmTokRem);
    snprintf(msg, sizeof(msg), "Groq token quota low (%d tokens left)!", usageStats.llmTokRem);
    const char* spoken = (activeLang == LANG_ES)
        ? "Aviso. La cuota de tokens de Groq est\xC3\xA1 baja."
        : "Warning. Groq token quota is running low.";
    triggerCreditAlert(badge, msg, true, spoken);
    return;
  }

  // Auto-clear Groq threshold alerts once quota recovers
  clearCreditAlertIfPrefix("GROQ");
}

static void syncActiveTtsDisplay() {
  const char* voiceDisp = getActiveTtsDisplay();
  strncpy(usageStats.ttsModel, voiceDisp, sizeof(usageStats.ttsModel) - 1);
  usageStats.ttsModel[sizeof(usageStats.ttsModel) - 1] = '\0';
  displayFaceUpdateUsage(usageStats);
}

static void setActiveFaceProfile(FaceProfile p) {
  activeFaceProfile = p;
  displayFaceSetProfile(p);
  syncActiveTtsDisplay();
}

static void setActiveLanguage(BotLanguage lang, const char* reason) {
  if (activeLang != lang) {
    activeLang = lang;
    syncActiveTtsDisplay();
    Serial.printf("[LANG] Switched -> %s (voice=%s, reason=%s)\n",
                  (lang == LANG_ES) ? "SPANISH" : "ENGLISH",
                  getActiveTtsVoice(),
                  reason ? reason : "?");
  }
}

static void initUsageMetadata() {
  strncpy(usageStats.sttProvider, STT_PROVIDER_NAME, sizeof(usageStats.sttProvider) - 1);
  strncpy(usageStats.sttModel,    STT_MODEL_DISPLAY, sizeof(usageStats.sttModel) - 1);
  strncpy(usageStats.llmProvider, LLM_PROVIDER_NAME, sizeof(usageStats.llmProvider) - 1);
  strncpy(usageStats.llmModel,    LLM_MODEL_DISPLAY, sizeof(usageStats.llmModel) - 1);
  strncpy(usageStats.ttsProvider, TTS_PROVIDER_NAME, sizeof(usageStats.ttsProvider) - 1);
  strncpy(usageStats.ttsModel,    TTS_MODEL_DISPLAY, sizeof(usageStats.ttsModel) - 1);
  sessionStartMs = millis();
  lastUsageMinute = sessionStartMs / 60000UL;
  displayFaceUpdateUsage(usageStats);
}

static void advanceUsageBucketsAndPublish() {
  unsigned long nowMin = millis() / 60000UL;
  if (nowMin > lastUsageMinute) {
    unsigned long shift = nowMin - lastUsageMinute;
    if (shift >= USAGE_HIST_BUCKETS) {
      memset(usageStats.histSttMicroUsd, 0, sizeof(usageStats.histSttMicroUsd));
      memset(usageStats.histLlmMicroUsd, 0, sizeof(usageStats.histLlmMicroUsd));
      memset(usageStats.histTtsMicroUsd, 0, sizeof(usageStats.histTtsMicroUsd));
    } else {
      for (int i = 0; i < USAGE_HIST_BUCKETS - (int)shift; i++) {
        usageStats.histSttMicroUsd[i] = usageStats.histSttMicroUsd[i + shift];
        usageStats.histLlmMicroUsd[i] = usageStats.histLlmMicroUsd[i + shift];
        usageStats.histTtsMicroUsd[i] = usageStats.histTtsMicroUsd[i + shift];
      }
      for (int i = USAGE_HIST_BUCKETS - (int)shift; i < USAGE_HIST_BUCKETS; i++) {
        usageStats.histSttMicroUsd[i] = 0.0f;
        usageStats.histLlmMicroUsd[i] = 0.0f;
        usageStats.histTtsMicroUsd[i] = 0.0f;
      }
    }
    lastUsageMinute = nowMin;
  }

  float elapsedMin = (float)(millis() - sessionStartMs) / 60000.0f;
  if (elapsedMin < 0.25f) elapsedMin = 0.25f;
  usageStats.sttRatePerMin  = usageStats.sttAudioSec / elapsedMin;
  usageStats.llmTokPerMin   = (float)usageStats.llmSessionTok / elapsedMin;
  usageStats.ttsCharsPerMin = (float)usageStats.ttsSessionChars / elapsedMin;
  displayFaceUpdateUsage(usageStats);
}

static void recordSttAudioSec(float sec) {
  if (sec <= 0.0f) return;
  advanceUsageBucketsAndPublish();
  float usd = sec * (STT_USD_PER_MIN / 60.0f);
  usageStats.sttAudioSec += sec;
  usageStats.sttSessionUsd += usd;
  usageStats.histSttMicroUsd[USAGE_HIST_BUCKETS - 1] += usd * 1e6f;
  if (usageStats.dgBalanceKnown && usageStats.dgBalanceUsd > usd) {
    usageStats.dgBalanceUsd -= usd;
  }
  advanceUsageBucketsAndPublish();
  checkCreditThresholds();
}

static void recordLlmUsage(uint32_t promptTok, uint32_t compTok,
                           int remReq, int limReq, int remTok, int limTok) {
  advanceUsageBucketsAndPublish();
  float usd = ((float)promptTok * LLM_IN_USD_PER_M + (float)compTok * LLM_OUT_USD_PER_M) * 1e-6f;
  usageStats.llmPromptTok  += promptTok;
  usageStats.llmCompTok    += compTok;
  usageStats.llmSessionTok += (promptTok + compTok);
  usageStats.llmSessionUsd += usd;
  usageStats.histLlmMicroUsd[USAGE_HIST_BUCKETS - 1] += usd * 1e6f;
  if (remReq >= 0) usageStats.llmReqRem   = remReq;
  if (limReq >= 0) usageStats.llmReqLimit = limReq;
  if (remTok >= 0) usageStats.llmTokRem   = remTok;
  if (limTok >= 0) usageStats.llmTokLimit = limTok;
  advanceUsageBucketsAndPublish();
  checkCreditThresholds();
}

static void recordTtsUsage(size_t charCount) {
  if (charCount == 0) return;
  advanceUsageBucketsAndPublish();
  float usd = ((float)charCount / 1000.0f) * TTS_USD_PER_1K_CHR;
  usageStats.ttsSessionChars += (uint32_t)charCount;
  usageStats.ttsSessionUsd   += usd;
  usageStats.histTtsMicroUsd[USAGE_HIST_BUCKETS - 1] += usd * 1e6f;
  if (usageStats.dgBalanceKnown && usageStats.dgBalanceUsd > usd) {
    usageStats.dgBalanceUsd -= usd;
  }
  advanceUsageBucketsAndPublish();
  checkCreditThresholds();
}

// One-shot startup check for exact Deepgram USD credit balance (uses sequential tlsClient)
static void fetchDeepgramBalance() {
  if (WiFi.status() != WL_CONNECTED) return;
  Serial.println("[BILLING] Querying Deepgram project balance...");
  tlsClient.stop();
  tlsClient.setInsecure();

  HTTPClient http;
  http.begin(tlsClient, "https://api.deepgram.com/v1/projects");
  http.addHeader("Authorization", "Token " + String(DEEPGRAM_API_KEY));
  http.setTimeout(5000);
  int code = http.GET();
  String projectId = "";
  if (code == HTTP_CODE_OK) {
    String body = http.getString();
    JsonDocument doc(&psramJsonAllocator);
    if (!deserializeJson(doc, body)) {
      const char* pid = doc["projects"][0]["project_id"];
      if (pid && strlen(pid) > 0) {
        projectId = String(pid);
      }
    }
  } else {
    Serial.printf("[BILLING] Deepgram /v1/projects HTTP %d (key may lack member/billing scope)\n", code);
  }
  http.end();
  tlsClient.stop();

  if (projectId.length() == 0) return;

  tlsClient.setInsecure();
  String balUrl = "https://api.deepgram.com/v1/projects/" + projectId + "/balances";
  http.begin(tlsClient, balUrl);
  http.addHeader("Authorization", "Token " + String(DEEPGRAM_API_KEY));
  http.setTimeout(5000);
  code = http.GET();
  if (code == HTTP_CODE_OK) {
    String body = http.getString();
    JsonDocument doc(&psramJsonAllocator);
    if (!deserializeJson(doc, body)) {
      JsonArray arr = doc["balances"].as<JsonArray>();
      float totalUsd = 0.0f;
      bool found = false;
      for (JsonObject b : arr) {
        totalUsd += b["amount"].as<float>();
        found = true;
      }
      if (found) {
        usageStats.dgBalanceUsd = totalUsd;
        usageStats.dgBalanceKnown = true;
        Serial.printf("[BILLING] Deepgram remaining balance: $%.2f\n", totalUsd);
        displayFaceUpdateUsage(usageStats);
        checkCreditThresholds();
      }
    }
  } else {
    Serial.printf("[BILLING] Deepgram /balances HTTP %d (key may lack billing:read scope)\n", code);
  }
  http.end();
  tlsClient.stop();
}

// =============================================================================
// REUSABLE [TAG:VALUE] COMMAND PARSER & LITTLEFS SFX PLAYBACK
// =============================================================================
struct BotCommands {
  String sfx = "";
  String face = "";
  String gear = "";
  String screen = "";
  String lang = "";
};

static bool hasSpanishLexicalCue(const String& text) {
  // Check unmistakable Spanish UTF-8 characters (¡, ¿, ñ, accented vowels)
  if (text.indexOf("\xC2\xBF") >= 0 || text.indexOf("\xC2\xA1") >= 0 ||
      text.indexOf("\xC3\xB1") >= 0 || text.indexOf("\xC3\x91") >= 0 ||
      text.indexOf("\xC3\xA1") >= 0 || text.indexOf("\xC3\xA9") >= 0 ||
      text.indexOf("\xC3\xAD") >= 0 || text.indexOf("\xC3\xB3") >= 0 ||
      text.indexOf("\xC3\xBA") >= 0) {
    return true;
  }
  String padded = " " + text + " ";
  padded.toLowerCase();
  static const char* cues[] = {
    " hola", " gracias", " buenos dias", " buenas tardes", " buenas noches",
    " como estas", " que tal", " por favor", " de nada", " puedes ", " quiero ",
    " dime ", " cual es ", " donde ", " porque ", " necesito ", " cuentame ", " hablamos "
  };
  for (size_t i = 0; i < sizeof(cues) / sizeof(cues[0]); i++) {
    if (padded.indexOf(cues[i]) >= 0) return true;
  }
  return false;
}

static bool detectExplicitLanguageSwitch(const String& prompt) {
  String low = prompt;
  low.toLowerCase();
  if (low.indexOf("speak spanish") >= 0 || low.indexOf("switch to spanish") >= 0 ||
      low.indexOf("spanish mode") >= 0 || low.indexOf("in spanish") >= 0 ||
      low.indexOf("to spanish") >= 0 || low.indexOf("habla espanol") >= 0 ||
      low.indexOf("habla espa\xC3\xB1ol") >= 0 || low.indexOf("en espanol") >= 0 ||
      low.indexOf("en espa\xC3\xB1ol") >= 0 || low.indexOf("modo espanol") >= 0 ||
      low.indexOf("modo espa\xC3\xB1ol") >= 0 || low.indexOf("a espanol") >= 0 ||
      low.indexOf("a espa\xC3\xB1ol") >= 0) {
    setActiveLanguage(LANG_ES, "voice trigger");
    return true;
  }
  if (low.indexOf("speak english") >= 0 || low.indexOf("switch to english") >= 0 ||
      low.indexOf("english mode") >= 0 || low.indexOf("in english") >= 0 ||
      low.indexOf("to english") >= 0 || low.indexOf("habla ingles") >= 0 ||
      low.indexOf("habla ingl\xC3\xA9s") >= 0 || low.indexOf("en ingles") >= 0 ||
      low.indexOf("en ingl\xC3\xA9s") >= 0 || low.indexOf("modo ingles") >= 0 ||
      low.indexOf("modo ingl\xC3\xA9s") >= 0 || low.indexOf("a ingles") >= 0 ||
      low.indexOf("a ingl\xC3\xA9s") >= 0) {
    setActiveLanguage(LANG_EN, "voice trigger");
    return true;
  }
  return false;
}

static void applyVisualCommands(const String& face, const String& gear, const String& screen = "") {
  if (face == "cat" || face == "kitty" || face == "kawaii" || face == "neko") {
    setActiveFaceProfile(PROFILE_CAT);
    Serial.println("[FACE] Switched profile -> KAWAII CAT");
  } else if (face == "bear" || face == "beaver" || face == "marmot" || face == "groundhog" || face == "woodchuck") {
    setActiveFaceProfile(PROFILE_BEAVER);
    Serial.println("[FACE] Switched profile -> BEAR/BEAVER");
  } else if (face == "spongebob" || face == "sponge" || face == "sponge_bob") {
    setActiveFaceProfile(PROFILE_SPONGEBOB);
    Serial.println("[FACE] Switched profile -> SPONGEBOB");
  } else if (face == "bmo" || face == "beemo") {
    setActiveFaceProfile(PROFILE_BMO);
    Serial.println("[FACE] Switched profile -> BMO (voice -> aura-2-amalthea-en)");
  } else if (face == "jake" || face == "jake_the_dog" || face == "dog") {
    setActiveFaceProfile(PROFILE_JAKE);
    Serial.println("[FACE] Switched profile -> JAKE THE DOG");
  } else if (face == "capybara" || face == "capy" || face == "carpincho") {
    setActiveFaceProfile(PROFILE_CAPYBARA);
    Serial.println("[FACE] Switched profile -> CAPYBARA");
  } else if (face == "tars" || face == "normal" || face == "default" || face == "robot") {
    setActiveFaceProfile(PROFILE_TARS);
    Serial.println("[FACE] Switched profile -> TARS");
  }

  if (gear == "helmet" || gear == "space_helmet" || gear == "astronaut" ||
      gear == "cosmonaut" || gear == "space_suit" || gear == "spacesuit") {
    displayFaceSetGear(GEAR_HELMET, true);
    Serial.println("[GEAR] Space Suit -> ON");
  } else if (gear == "no_helmet" || gear == "helmet_off" || gear == "no_suit") {
    displayFaceSetGear(GEAR_HELMET, false);
    Serial.println("[GEAR] Space Suit -> OFF");
  } else if (gear == "shades" || gear == "sunglasses" || gear == "glasses" || gear == "wayfarers") {
    displayFaceSetGear(GEAR_SUNGLASSES, true);
    Serial.println("[GEAR] Wayfarers -> ON");
  } else if (gear == "no_shades" || gear == "no_sunglasses" || gear == "shades_off") {
    displayFaceSetGear(GEAR_SUNGLASSES, false);
    Serial.println("[GEAR] Wayfarers -> OFF");
  } else if (gear == "clear" || gear == "none" || gear == "off") {
    displayFaceClearGear();
    Serial.println("[GEAR] Cleared all accessories");
  }

  if (screen == "info" || screen == "usage" || screen == "tokens" || screen == "stats") {
    displayFaceSetScreen(SCREEN_INFO);
    Serial.println("[SCREEN] Mode -> INFO");
  } else if (screen == "face" || screen == "chat" || screen == "normal") {
    displayFaceSetScreen(SCREEN_FACE);
    Serial.println("[SCREEN] Mode -> FACE");
  }
}

static void applyInstantVoiceVisuals(const String& prompt) {
  String low = prompt;
  low.toLowerCase();

  bool wantsOff = (low.indexOf("take off") >= 0 || low.indexOf("remove") >= 0 ||
                   low.indexOf("off your") >= 0 || low.indexOf("no ") >= 0 ||
                   low.indexOf("without") >= 0 || low.indexOf("clear") >= 0 ||
                   low.indexOf("quitate") >= 0 || low.indexOf("qu\xC3\xADtate") >= 0 ||
                   low.indexOf("sin ") >= 0);

  // Screen mode switching (Info Screen <-> Normal Chat Face Screen)
  if (low.indexOf("info screen") >= 0 || low.indexOf("token info") >= 0 ||
      low.indexOf("token screen") >= 0 || low.indexOf("usage screen") >= 0 ||
      low.indexOf("credit screen") >= 0 || low.indexOf("credits screen") >= 0 ||
      low.indexOf("stats screen") >= 0 || low.indexOf("billing screen") >= 0 ||
      low.indexOf("spend screen") >= 0 || low.indexOf("show me the token") >= 0 ||
      low.indexOf("show usage") >= 0 || low.indexOf("show credits") >= 0) {
    displayFaceSetScreen(SCREEN_INFO);
    Serial.println("[SCREEN] Voice trigger -> INFO");
  } else if (low.indexOf("chat screen") >= 0 || low.indexOf("normal screen") >= 0 ||
             low.indexOf("face screen") >= 0 || low.indexOf("normal chat") >= 0 ||
             low.indexOf("back to chat") >= 0 || low.indexOf("show your face") >= 0 ||
             low.indexOf("hide info") >= 0 || low.indexOf("exit info") >= 0 ||
             low.indexOf("close info") >= 0) {
    displayFaceSetScreen(SCREEN_FACE);
    Serial.println("[SCREEN] Voice trigger -> FACE");
  }

  // Face profiles (TARS, Kawaii Cat, Bear/Beaver/Marmot, SpongeBob, BMO, Jake, Capybara)
  if ((low.indexOf("cat face") >= 0 || low.indexOf("be a cat") >= 0 ||
       low.indexOf("kawaii") >= 0 || low.indexOf("kitty") >= 0 ||
       low.indexOf("cat mode") >= 0 || low.indexOf("switch to cat") >= 0 ||
       low.indexOf("cara de gato") >= 0 || low.indexOf("gatito") >= 0) &&
      low.indexOf("stretch") < 0) {
    setActiveFaceProfile(PROFILE_CAT);
    displayFaceSetScreen(SCREEN_FACE);
    Serial.println("[FACE] Voice trigger -> KAWAII CAT");
  } else if (low.indexOf("bear") >= 0 || low.indexOf("beaver") >= 0 ||
             low.indexOf("marmot") >= 0 || low.indexOf("groundhog") >= 0 ||
             low.indexOf("woodchuck") >= 0 || low.indexOf("cara de oso") >= 0 ||
             low.indexOf("castor") >= 0) {
    setActiveFaceProfile(PROFILE_BEAVER);
    displayFaceSetScreen(SCREEN_FACE);
    Serial.println("[FACE] Voice trigger -> BEAR/BEAVER");
  } else if (low.indexOf("spongebob") >= 0 || low.indexOf("sponge bob") >= 0 ||
             low.indexOf("bob esponja") >= 0) {
    setActiveFaceProfile(PROFILE_SPONGEBOB);
    displayFaceSetScreen(SCREEN_FACE);
    Serial.println("[FACE] Voice trigger -> SPONGEBOB");
  } else if (low.indexOf("bmo") >= 0 || low.indexOf("beemo") >= 0 ||
             low.indexOf("b-mo") >= 0 || low.indexOf("be mo") >= 0) {
    setActiveFaceProfile(PROFILE_BMO);
    displayFaceSetScreen(SCREEN_FACE);
    Serial.println("[FACE] Voice trigger -> BMO (voice -> aura-2-amalthea-en)");
  } else if (low.indexOf("jake") >= 0 || low.indexOf("adventure time dog") >= 0) {
    setActiveFaceProfile(PROFILE_JAKE);
    displayFaceSetScreen(SCREEN_FACE);
    Serial.println("[FACE] Voice trigger -> JAKE THE DOG");
  } else if (low.indexOf("capybara") >= 0 || low.indexOf("capy") >= 0 ||
             low.indexOf("cappy") >= 0 || low.indexOf("carpincho") >= 0 ||
             low.indexOf("chiguiro") >= 0 || low.indexOf("chig\xC3\xBCiro") >= 0) {
    setActiveFaceProfile(PROFILE_CAPYBARA);
    displayFaceSetScreen(SCREEN_FACE);
    Serial.println("[FACE] Voice trigger -> CAPYBARA");
  } else if (low.indexOf("normal face") >= 0 || low.indexOf("default face") >= 0 ||
             low.indexOf("tars face") >= 0 || low.indexOf("robot face") >= 0 ||
             low.indexOf("regular face") >= 0 || low.indexOf("reset face") >= 0 ||
             low.indexOf("back to normal") >= 0 || low.indexOf("cara normal") >= 0) {
    setActiveFaceProfile(PROFILE_TARS);
    displayFaceSetScreen(SCREEN_FACE);
    if (low.indexOf("reset") >= 0 || low.indexOf("back to normal") >= 0) {
      displayFaceClearGear();
    }
    Serial.println("[FACE] Voice trigger -> TARS");
  }

  // Space Suit / Helmet & Wayfarer sunglasses accessories
  if (low.indexOf("space suit") >= 0 || low.indexOf("spacesuit") >= 0 ||
      low.indexOf("helmet") >= 0 || low.indexOf("astronaut") >= 0 ||
      low.indexOf("cosmonaut") >= 0 || low.indexOf("visor") >= 0 ||
      low.indexOf("suit up") >= 0 || low.indexOf("traje espacial") >= 0 ||
      low.indexOf("casco") >= 0) {
    displayFaceSetGear(GEAR_HELMET, !wantsOff);
    Serial.printf("[GEAR] Voice trigger Space Suit -> %s\n", wantsOff ? "OFF" : "ON");
  }
  if (low.indexOf("sunglass") >= 0 || low.indexOf("shades") >= 0 ||
      low.indexOf("wayfarer") >= 0 || low.indexOf("ray-ban") >= 0 ||
      low.indexOf("rayban") >= 0 || low.indexOf("cool glasses") >= 0 ||
      low.indexOf("gafas de sol") >= 0 || low.indexOf("lentes de sol") >= 0) {
    displayFaceSetGear(GEAR_SUNGLASSES, !wantsOff);
    Serial.printf("[GEAR] Voice trigger Wayfarers -> %s\n", wantsOff ? "OFF" : "ON");
  }
  if (low.indexOf("take everything off") >= 0 || low.indexOf("remove everything") >= 0 ||
      low.indexOf("clear accessories") >= 0) {
    displayFaceClearGear();
    Serial.println("[GEAR] Voice trigger -> CLEAR");
  }

  // SomaFM Internet Radio triggers (Illinois Street Lounge, Bossa Beyond, Underground 80s)
  if (low.indexOf("department store") >= 0 || low.indexOf("elevator music") >= 0 ||
      low.indexOf("spongebob music") >= 0 || low.indexOf("sponge bob music") >= 0 ||
      low.indexOf("tacky music") >= 0 || low.indexOf("soothing modern music") >= 0 ||
      low.indexOf("cheesy music") >= 0 || low.indexOf("muzak") >= 0 ||
      low.indexOf("musak") >= 0 || low.indexOf("waiting room music") >= 0 ||
      low.indexOf("hold music") >= 0 || low.indexOf("lounge music") >= 0 ||
      low.indexOf("illinois street") >= 0 || low.indexOf("bachelor pad") >= 0 ||
      low.indexOf("exotica") >= 0 || low.indexOf("elevador") >= 0 ||
      low.indexOf("ascensor") >= 0) {
    pendingRadioStation = RADIO_LOUNGE;
    pendingRadio = true;
    Serial.println("[RADIO] Voice trigger -> SomaFM Illinois Street Lounge");
  } else if (low.indexOf("bossa") >= 0 || low.indexOf("bosa") >= 0 ||
             low.indexOf("brazilian") >= 0 || low.indexOf("brasil") >= 0 ||
             low.indexOf("samba") >= 0) {
    pendingRadioStation = RADIO_BOSSA;
    pendingRadio = true;
    Serial.println("[RADIO] Voice trigger -> SomaFM Bossa Beyond");
  } else if (low.indexOf("80s") >= 0 || low.indexOf("eighties") >= 0 ||
             low.indexOf("soma fm") >= 0 || low.indexOf("somafm") >= 0 ||
             low.indexOf("play radio") >= 0 || low.indexOf("play the radio") >= 0 ||
             low.indexOf("play some music") >= 0 || low.indexOf("los 80") >= 0 ||
             low.indexOf("ochenta") >= 0) {
    pendingRadioStation = RADIO_U80S;
    pendingRadio = true;
    Serial.println("[RADIO] Voice trigger -> SomaFM Underground 80s");
  }

  // On-demand sleep / screensaver voice triggers
  if (low.indexOf("go to sleep") >= 0 || low.indexOf("sleep mode") >= 0 ||
      low.indexOf("take a nap") >= 0 || low.indexOf("screensaver") >= 0 ||
      low.indexOf("screen saver") >= 0 || low.indexOf("starfield") >= 0 ||
      low.indexOf("lightspeed") >= 0 || low.indexOf("light speed") >= 0 ||
      low.indexOf("hyperspace") >= 0 || low.indexOf("play pong") >= 0 ||
      low.indexOf("space invaders") >= 0 || low.indexOf("penrose") >= 0 ||
      low.indexOf("tiling") >= 0 || low.indexOf("kites") >= 0 ||
      low.indexOf("darts") >= 0 || low.indexOf("light cycle") >= 0 ||
      low.indexOf("lightcycle") >= 0 || low.indexOf("tron") >= 0 ||
      low.indexOf("asteroid") >= 0 || low.indexOf("goose") >= 0 ||
      low.indexOf("honk") >= 0 || low.indexOf("a dormir") >= 0 ||
      low.indexOf("modo dormir") >= 0 || low.indexOf("ganso") >= 0) {
    pendingSleep = true;
    if (low.indexOf("star") >= 0 || low.indexOf("lightspeed") >= 0 ||
        low.indexOf("light speed") >= 0 || low.indexOf("hyperspace") >= 0) {
      requestedScreensaver = 0;
    } else if (low.indexOf("pong") >= 0) {
      requestedScreensaver = 1;
    } else if (low.indexOf("invader") >= 0) {
      requestedScreensaver = 2;
    } else if (low.indexOf("geometr") >= 0 || low.indexOf("shape") >= 0) {
      requestedScreensaver = 3;
    } else if (low.indexOf("penrose") >= 0 || low.indexOf("tiling") >= 0 ||
               low.indexOf("kites") >= 0 || low.indexOf("darts") >= 0) {
      requestedScreensaver = 4;
    } else if (low.indexOf("light cycle") >= 0 || low.indexOf("lightcycle") >= 0 ||
               low.indexOf("tron") >= 0) {
      requestedScreensaver = 5;
    } else if (low.indexOf("asteroid") >= 0) {
      requestedScreensaver = 6;
    } else if (low.indexOf("goose") >= 0 || low.indexOf("honk") >= 0 ||
               low.indexOf("ganso") >= 0) {
      requestedScreensaver = 7;
    } else {
      requestedScreensaver = -1; // Pick one of the 8 screensavers at random
    }
    Serial.printf("[SLEEP] Voice trigger queued (saver=%d)\n", requestedScreensaver);
  }
}

static BotCommands extractBotCommands(String& reply) {
  BotCommands cmds;
  String cleaned = "";
  int pos = 0;
  while (pos < (int)reply.length()) {
    int openIdx = reply.indexOf('[', pos);
    if (openIdx < 0) {
      cleaned += reply.substring(pos);
      break;
    }
    int closeIdx = reply.indexOf(']', openIdx + 1);
    if (closeIdx < 0) {
      cleaned += reply.substring(pos);
      break;
    }
    String inner = reply.substring(openIdx + 1, closeIdx);
    int colonIdx = inner.indexOf(':');
    if (colonIdx > 0) {
      String key = inner.substring(0, colonIdx);
      String val = inner.substring(colonIdx + 1);
      key.trim();
      key.toUpperCase();
      val.trim();
      val.toLowerCase();
      if (key == "SFX" && val.length() > 0) {
        cmds.sfx = val;
        cleaned += reply.substring(pos, openIdx);
        pos = closeIdx + 1;
        continue;
      } else if (key == "FACE" && val.length() > 0) {
        cmds.face = val;
        cleaned += reply.substring(pos, openIdx);
        pos = closeIdx + 1;
        continue;
      } else if (key == "GEAR" && val.length() > 0) {
        cmds.gear = val;
        applyVisualCommands("", val, "");
        cleaned += reply.substring(pos, openIdx);
        pos = closeIdx + 1;
        continue;
      } else if (key == "SCREEN" && val.length() > 0) {
        cmds.screen = val;
        applyVisualCommands("", "", val);
        cleaned += reply.substring(pos, openIdx);
        pos = closeIdx + 1;
        continue;
      } else if (key == "SLEEP") {
        pendingSleep = true;
        cleaned += reply.substring(pos, openIdx);
        pos = closeIdx + 1;
        continue;
      } else if (key == "RADIO") {
        if (val.indexOf("lounge") >= 0 || val.indexOf("illstreet") >= 0 ||
            val.indexOf("elevator") >= 0 || val.indexOf("muzak") >= 0) {
          pendingRadioStation = RADIO_LOUNGE;
        } else if (val.indexOf("bossa") >= 0 || val.indexOf("bosa") >= 0) {
          pendingRadioStation = RADIO_BOSSA;
        } else {
          pendingRadioStation = RADIO_U80S;
        }
        pendingRadio = true;
        cleaned += reply.substring(pos, openIdx);
        pos = closeIdx + 1;
        continue;
      } else if (key == "LANG" && val.length() > 0) {
        cmds.lang = val;
        cleaned += reply.substring(pos, openIdx);
        pos = closeIdx + 1;
        continue;
      }
    }
    cleaned += reply.substring(pos, closeIdx + 1);
    pos = closeIdx + 1;
  }
  cleaned.replace("  ", " ");
  cleaned.trim();
  reply = cleaned;
  return cmds;
}

static void detectVoiceSfxFallback(const String& prompt, BotCommands& cmds) {
  if (cmds.sfx.length() > 0) return;
  String low = prompt;
  low.toLowerCase();
  if (low.indexOf("imperial march") >= 0 || low.indexOf("death march") >= 0 ||
      low.indexOf("darth vader") >= 0) {
    cmds.sfx = "imperial";
  } else if (low.indexOf("r2") >= 0 || low.indexOf("artoo") >= 0 ||
             low.indexOf("astromech") >= 0 || low.indexOf("droid sound") >= 0) {
    if (low.indexOf("nervous") >= 0 || low.indexOf("apprehen") >= 0 ||
        low.indexOf("scared") >= 0 || low.indexOf("worried") >= 0 ||
        low.indexOf("cave") >= 0 || low.indexOf("spooky") >= 0 ||
        low.indexOf("low") >= 0) {
      cmds.sfx = "r2d2_nervous";
    } else if (low.indexOf("excited") >= 0 || low.indexOf("happy") >= 0) {
      cmds.sfx = "r2d2_excited";
    } else {
      cmds.sfx = "r2d2";
    }
  } else if (low.indexOf("soft chime") >= 0 || low.indexOf("gentle chime") >= 0 ||
             low.indexOf("warm chime") >= 0 || low.indexOf("marimba") >= 0) {
    cmds.sfx = "chime_soft";
  } else if (low.indexOf("alert chime") >= 0 || low.indexOf("bridge chime") >= 0 ||
             low.indexOf("sonar chime") >= 0 || low.indexOf("console chime") >= 0) {
    cmds.sfx = "chime_alert";
  } else if (low.indexOf("clip 1") >= 0 || low.indexOf("clip one") >= 0) {
    cmds.sfx = "clip1";
  } else if (low.indexOf("clip 2") >= 0 || low.indexOf("clip two") >= 0) {
    cmds.sfx = "clip2";
  } else if (low.indexOf("clip 3") >= 0 || low.indexOf("clip three") >= 0) {
    cmds.sfx = "clip3";
  } else if (low.indexOf("clip 4") >= 0 || low.indexOf("clip four") >= 0) {
    cmds.sfx = "clip4";
  } else if (low.indexOf("play a chime") >= 0 || low.indexOf("play chime") >= 0 ||
             low.indexOf("play the chime") >= 0 || low.indexOf("sound a chime") >= 0) {
    cmds.sfx = "chime";
  }
}

static void pumpWsDuringSfx() {
  if (wsActive) {
    webSocket.loop();
  }
}

static bool checkButtonStop() {
  return (digitalRead(WAKE_BUTTON_PIN) == LOW);
}

static void playLittleFsSfx(const String& sfxName) {
  if (sfxName.length() == 0) return;

  String lowerName = sfxName;
  lowerName.toLowerCase();
  bool isChime = (lowerName.indexOf("chime") >= 0);

  // Invariant 5: Gate mic before speaker playback
  isSpeaking = true;
  currentState = STATE_SPEAKING;
  if (isChime) {
    // Keep mouth still during chimes (even when exiting FACE_SPEAKING like radio mode)
    displayFaceSetSpeakLevel(0.0f);
    displayFaceSetState(FACE_LISTENING);
  } else {
    displayFaceSetState(FACE_SPEAKING);
  }
  i2s_stop(I2S_MIC_PORT);

  String pretty = sfxName;
  pretty.replace("_", " ");
  pretty.toUpperCase();
  displayFaceSetCaption("SFX", pretty.c_str());

  if (wsActive && webSocket.isConnected()) {
    webSocket.sendTXT("{\"type\":\"KeepAlive\"}");
    webSocket.loop();
  }

  bool ok = sfxPlayClip(sfxName.c_str(),
                        I2S_SPEAKER_PORT,
                        psramPlayBuf,
                        HTTP_STREAM_BUF_SIZE,
                        1.5f,
                        isChime ? nullptr : displayFaceSetSpeakLevel,
                        pumpWsDuringSfx,
                        checkButtonStop);

  displayFaceSetSpeakLevel(0.0f);
  if (ok) {
    drainSpeakerDMA();
  } else {
    i2s_zero_dma_buffer(I2S_SPEAKER_PORT);
  }

  // Invariant 5: Restart & flush mic DMA
  delay(20);
  i2s_start(I2S_MIC_PORT);
  flushMicDMA();

  if (wsActive && webSocket.isConnected()) {
    webSocket.sendTXT("{\"type\":\"KeepAlive\"}");
    webSocket.loop();
  }

  isSpeaking = false;
  currentState = STATE_LISTENING;
  displayFaceSetState(FACE_LISTENING);
}

// =============================================================================
// STEP 4: SOMAFM INTERNET RADIO MODE (B BUTTON, CLAP, OR SHOUT TO STOP)
// =============================================================================
static unsigned long radioStartMs = 0;
static float radioMicFloor = 400.0f;
static float radioPeakFloor = 2000.0f;
static int radioShoutHits = 0;
static unsigned long radioLastClapMs = 0;
static unsigned long radioLastMicLogMs = 0;
static const char* activeRadioTag = "80s FM";

static void onRadioTitleUpdate(const char* title) {
  displayFaceSetCaption(activeRadioTag, title);
}

static bool checkRadioInterrupt() {
  // 1. Instant onboard B button stop
  if (digitalRead(WAKE_BUTTON_PIN) == LOW) {
    delay(25);
    if (digitalRead(WAKE_BUTTON_PIN) == LOW) {
      Serial.println("[RADIO] Stopped via B button.");
      return true;
    }
  }

  // 2. Drain up to 4 ready non-blocking mic frames so brief claps are never missed
  for (int f = 0; f < 4; f++) {
    size_t bytes_read = 0;
    if (i2s_read(I2S_MIC_PORT, (void*)psramMicRaw32, BUFFER_SIZE * sizeof(int32_t), &bytes_read, 0) != ESP_OK ||
        bytes_read == 0) {
      break;
    }
    size_t samples = bytes_read / sizeof(int32_t);
    int64_t meanSum = 0;
    for (size_t i = 0; i < samples; i++) meanSum += (psramMicRaw32[i] >> 8);
    int32_t mean24 = (int32_t)(meanSum / (int64_t)samples);

    long sum = 0;
    int32_t framePeak = 0;
    for (size_t i = 0; i < samples; i++) {
      int32_t v = ((psramMicRaw32[i] >> 8) - mean24) >> 5;
      if (v > 32767) v = 32767; else if (v < -32768) v = -32768;
      int32_t av = (v < 0) ? -v : v;
      sum += av;
      if (av > framePeak) framePeak = av;
    }
    float lvl = (float)sum / (float)samples;
    unsigned long nowMs = millis();
    unsigned long age = nowMs - radioStartMs;

    if (age < 2200) {
      if (age > 400 && lvl < 2200.0f) {
        radioMicFloor  = radioMicFloor * 0.85f + lvl * 0.15f;
        radioPeakFloor = radioPeakFloor * 0.85f + (float)framePeak * 0.15f;
      }
      radioShoutHits = 0;
      radioLastClapMs = 0;
      continue;
    }

    if (lvl < radioMicFloor * 2.0f) {
      radioMicFloor  = radioMicFloor * 0.96f + lvl * 0.04f;
      radioPeakFloor = radioPeakFloor * 0.96f + (float)framePeak * 0.04f;
      if (radioMicFloor < 220.0f)  radioMicFloor = 220.0f;
      if (radioPeakFloor < 1400.0f) radioPeakFloor = 1400.0f;
    }

    float shoutThresh = (radioMicFloor * 2.4f > 1400.0f) ? (radioMicFloor * 2.4f) : 1400.0f;
    float clapPeakThresh = (radioPeakFloor * 3.0f > 9500.0f) ? (radioPeakFloor * 3.0f) : 9500.0f;

    if (nowMs - radioLastMicLogMs > 2000) {
      Serial.printf("[RADIO MIC] lvl=%.0f (floor=%.0f thr=%.0f) | peak=%d (pThr=%.0f)\n",
                    lvl, radioMicFloor, shoutThresh, (int)framePeak, clapPeakThresh);
      radioLastMicLogMs = nowMs;
    }

    // Trigger A: Very sharp single loud clap right near mic
    if (framePeak > 20000 && framePeak > (int32_t)(radioPeakFloor * 3.8f)) {
      Serial.printf("[RADIO] Stopped via loud clap (peak=%d floor=%.0f)\n", (int)framePeak, radioPeakFloor);
      return true;
    }

    // Trigger B: Crisp double-clap within 1.6 seconds
    if ((float)framePeak > clapPeakThresh) {
      if (radioLastClapMs > 0 && (nowMs - radioLastClapMs) >= 140 && (nowMs - radioLastClapMs) <= 1600) {
        Serial.printf("[RADIO] Stopped via double-clap (peak=%d)\n", (int)framePeak);
        return true;
      }
      radioLastClapMs = nowMs;
    }

    // Trigger C: Sustained shout/speaking near mic (~130 ms above threshold)
    if (lvl > shoutThresh) {
      radioShoutHits++;
      if (radioShoutHits >= 4) {
        Serial.printf("[RADIO] Stopped via voice/shout (lvl=%.0f floor=%.0f)\n", lvl, radioMicFloor);
        return true;
      }
    } else if (radioShoutHits > 0) {
      radioShoutHits--;
    }
  }
  return false;
}

static void runSomaFMRadio(RadioStation station) {
  pendingRadio = false;
  const char* streamPath  = "/u80s-128-mp3";
  const char* stationName = "SomaFM Underground 80s";
  activeRadioTag          = "80s FM";

  switch (station) {
    case RADIO_BOSSA:
      streamPath  = "/bossa-128-mp3";
      stationName = "SomaFM Bossa Beyond";
      activeRadioTag = "BOSSA";
      break;
    case RADIO_LOUNGE:
      streamPath  = "/illstreet-128-mp3";
      stationName = "SomaFM Illinois Street Lounge";
      activeRadioTag = "LOUNGE";
      break;
    case RADIO_U80S:
    default:
      break;
  }

  Serial.printf("[RADIO] Entering %s mode (pausing Deepgram WSS)...\n", stationName);
  pauseDeepgramWSS(); // $0 STT spend + full SRAM for MP3DecoderHelix

  isSpeaking = true;
  currentState = STATE_SPEAKING;
  displayFaceSetScreen(SCREEN_FACE);
  displayFaceSetState(FACE_SPEAKING);
  String tuningMsg = String("Tuning ") + stationName + "...";
  displayFaceSetCaption(activeRadioTag, tuningMsg.c_str());

  // Keep mic running locally ONLY for clap/shout stop detection (NOT sent to Deepgram)
  i2s_start(I2S_MIC_PORT);
  flushMicDMA();
  radioStartMs = millis();
  radioMicFloor = 400.0f;
  radioPeakFloor = 2000.0f;
  radioShoutHits = 0;
  radioLastClapMs = 0;
  radioLastMicLogMs = 0;

  bool ok = radioPlaySomaFM(streamPath,
                            stationName,
                            I2S_SPEAKER_PORT,
                            psramPlayBuf,
                            HTTP_STREAM_BUF_SIZE,
                            0.65f, // Music-only gain reduction (mastered tracks run hotter than TTS!)
                            displayFaceSetSpeakLevel,
                            onRadioTitleUpdate,
                            checkRadioInterrupt);

  displayFaceSetSpeakLevel(0.0f);
  drainSpeakerDMA();

  if (!ok) {
    displayFaceSetTransientStatus("SomaFM unavailable!", 3000);
  } else {
    // Quick confirmation chime on exit
    playLittleFsSfx("chime_soft");
  }

  // Wait until B button is released before resuming chat
  while (digitalRead(WAKE_BUTTON_PIN) == LOW) { delay(20); }

  lastActivityMs = millis();
  isSpeaking = false;
  currentState = STATE_LISTENING;
  displayFaceSetState(FACE_LISTENING);
  displayFaceSetStatus("Connecting Deepgram...");
  resumeDeepgramWSS();
  flushMicDMA();
}

static float sleepNoiseFloor = 300.0f;
static int sleepVoiceFrames = 0;
static int sleepClapFrames = 0;
static unsigned long sleepEnteredAtMs = 0;

static void enterSleepMode(int startSaver) {
  Serial.println("[SLEEP] Entering sleep mode — disconnecting Deepgram WSS ($0 idle STT)...");
  pendingSleep = false;
  requestedScreensaver = -1;
  pauseDeepgramWSS();

  committedTranscript = "";
  interimTranscript = "";
  utteranceEsHits = 0;
  utteranceEnHits = 0;
  sleepNoiseFloor = 300.0f;
  sleepVoiceFrames = 0;
  sleepClapFrames = 0;
  sleepEnteredAtMs = millis();

  currentState = STATE_SLEEP;
  displayFaceSetScreen(SCREEN_FACE);
  displayFaceSetScreensaver(startSaver);
  displayFaceSetState(FACE_SLEEP);
  flushMicDMA();
}

static void wakeFromSleep(const char* reason) {
  Serial.printf("[WAKE] Waking from sleep via %s!\n", reason);
  lastActivityMs = millis();
  sleepVoiceFrames = 0;
  sleepClapFrames = 0;

  displayFaceSetState(FACE_LISTENING);
  displayFaceSetStatus("Waking up...");
  playLittleFsSfx("chime");

  lastActivityMs = millis();
  pinMode(WAKE_BUTTON_PIN, INPUT_PULLUP);
  if (WiFi.status() != WL_CONNECTED) {
    displayFaceSetStatus("Reconnecting Wi-Fi...");
    Serial.println("[WAKE] Wi-Fi dropped during sleep — scanning known networks...");
    if (wifiMulti.run(6000) == WL_CONNECTED) {
      Serial.printf("[WAKE] Wi-Fi connected: %s (%s, RSSI %d dBm)\n",
                    WiFi.SSID().c_str(), WiFi.localIP().toString().c_str(), WiFi.RSSI());
    }
  }
  displayFaceSetStatus("Connecting Deepgram...");
  lastActivityMs = millis();
  currentState = STATE_LISTENING;
  displayFaceSetState(FACE_LISTENING);
  resumeDeepgramWSS();
  flushMicDMA();
}

// =============================================================================
// GROQ LLM QUERY FUNCTION (INVARIANT 4: SINGLE-TLS SEQUENCING & PSRAM JSON)
// =============================================================================
static int sessionGroqTokens = 0;

static String buildLiveTelemetryPrompt() {
  char buf[580];
  float elapsedMin = (float)(millis() - sessionStartMs) / 60000.0f;
  if (elapsedMin < 0.1f) elapsedMin = 0.1f;

  char clockStr[36] = "unknown";
  struct tm ti;
  if (getLocalTime(&ti, 0)) {
    strftime(clockStr, sizeof(clockStr), "%a %b %d %Y %I:%M %p", &ti);
  }

  float dgSessUsd  = usageStats.sttSessionUsd + usageStats.ttsSessionUsd;
  float totSessUsd = dgSessUsd + usageStats.llmSessionUsd;
  float dgBurnPerHr = (dgSessUsd / elapsedMin) * 60.0f;

  char dgLine[220];
  if (usageStats.dgBalanceKnown && usageStats.dgBalanceUsd >= 0.0f) {
    char forecast[88] = "warming up";
    if (dgBurnPerHr > 0.0005f && elapsedMin >= 0.5f) {
      float hrsLeft = usageStats.dgBalanceUsd / dgBurnPerHr;
      if (hrsLeft >= 48.0f) {
        snprintf(forecast, sizeof(forecast), "~%.1f days (~%.0f active hrs) at $%.3f/hr",
                 hrsLeft / 24.0f, hrsLeft, dgBurnPerHr);
      } else if (hrsLeft >= 1.0f) {
        snprintf(forecast, sizeof(forecast), "~%.1f active hrs at $%.3f/hr", hrsLeft, dgBurnPerHr);
      } else {
        snprintf(forecast, sizeof(forecast), "~%.0f active min at $%.3f/hr", hrsLeft * 60.0f, dgBurnPerHr);
      }
    } else {
      float sttHrs = (usageStats.dgBalanceUsd / STT_USD_PER_MIN) / 60.0f;
      snprintf(forecast, sizeof(forecast), "~%.1f hrs continuous STT (burn rate warming up)", sttHrs);
    }
    snprintf(dgLine, sizeof(dgLine),
             "Deepgram balance=$%.2f (alert<=$%.2f; runway=%s). "
             "Session STT=%.0fs ($%.4f @ $0.0052/min), TTS=%u chars ($%.4f @ $0.03/1k).",
             usageStats.dgBalanceUsd, DEEPGRAM_LOW_CREDIT_USD, forecast,
             usageStats.sttAudioSec, usageStats.sttSessionUsd,
             (unsigned int)usageStats.ttsSessionChars, usageStats.ttsSessionUsd);
  } else {
    snprintf(dgLine, sizeof(dgLine),
             "Deepgram balance=unavailable (key lacks billing:read). "
             "Session STT=%.0fs ($%.4f @ $0.0052/min), TTS=%u chars ($%.4f @ $0.03/1k).",
             usageStats.sttAudioSec, usageStats.sttSessionUsd,
             (unsigned int)usageStats.ttsSessionChars, usageStats.ttsSessionUsd);
  }

  char groqLine[180];
  if (usageStats.llmReqRem >= 0 && usageStats.llmReqLimit > 0) {
    snprintf(groqLine, sizeof(groqLine),
             "Groq (%s) quota=%d/%d reqs/day, %d/%d tok/min (rate limits, not USD). "
             "Session LLM=%u tok ($%.5f @ $0.075/1M in, $0.30/1M out).",
             LLM_MODEL_DISPLAY,
             usageStats.llmReqRem, usageStats.llmReqLimit,
             usageStats.llmTokRem >= 0 ? usageStats.llmTokRem : 0,
             usageStats.llmTokLimit > 0 ? usageStats.llmTokLimit : 0,
             (unsigned int)usageStats.llmSessionTok, usageStats.llmSessionUsd);
  } else {
    snprintf(groqLine, sizeof(groqLine),
             "Groq (%s) session=%u tok ($%.5f @ $0.075/1M in, $0.30/1M out).",
             LLM_MODEL_DISPLAY,
             (unsigned int)usageStats.llmSessionTok, usageStats.llmSessionUsd);
  }

  snprintf(buf, sizeof(buf),
           " LIVE TELEMETRY (if asked about time, credits, quotas, burn rate, or runway, use ONLY these exact numbers; never invent rates): "
           "Time=%s; Session=%.1f min; TotalSpend=$%.4f; %s %s",
           clockStr, elapsedMin, totSessUsd, dgLine, groqLine);
  return String(buf);
}

void sendToGroq(String prompt) {
  prompt.trim();
  if (prompt.length() < 2) return;

  currentState = STATE_PROCESSING_LLM;
  displayFaceSetState(FACE_THINKING);
  if (prompt.startsWith("System boot complete.")) {
    displayFaceSetStatus("Waking up...");
  } else {
    applyInstantVoiceVisuals(prompt);
    displayFaceSetCaption("YOU", prompt.c_str());
  }

  // Invariant 4 Rule 2: Keep Deepgram WSS connected if internal heap >= 120 KB;
  // otherwise disconnect WSS to protect mbedTLS heap headroom.
  if (heap_caps_get_free_size(MALLOC_CAP_INTERNAL) < SAFE_TLS_HEAP_MIN) {
    pauseDeepgramWSS();
  } else if (wsActive && webSocket.isConnected()) {
    webSocket.sendTXT("{\"type\":\"KeepAlive\"}");
    webSocket.loop();
  }

  addToHistory("user", prompt);

  Serial.print("Sending to Groq: ");
  Serial.println(prompt);

  tlsClient.stop();
  tlsClient.setInsecure();

  HTTPClient http;
  http.begin(tlsClient, "https://api.groq.com/openai/v1/chat/completions");
  http.addHeader("Authorization", "Bearer " + String(GROQ_API_KEY));
  http.addHeader("Content-Type", "application/json");
  const char* groqHdrKeys[] = {
    "x-ratelimit-remaining-requests",
    "x-ratelimit-limit-requests",
    "x-ratelimit-remaining-tokens",
    "x-ratelimit-limit-tokens"
  };
  http.collectHeaders(groqHdrKeys, 4);
  http.setTimeout(15000);

  // Connect AFTER http.begin() so beginInternal() doesn't disconnect our socket
  unsigned long tLlmTls0 = millis();
  bool llmConnected = tlsClient.connect("api.groq.com", 443);
  trace.llmTlsMs = millis() - tLlmTls0;
  if (!llmConnected) {
    Serial.printf("[LLM] ERROR: TLS connect to api.groq.com failed in %lu ms\n", trace.llmTlsMs);
  }

  JsonDocument doc(&psramJsonAllocator);
  doc["model"] = LLM_MODEL_ID;
  doc["reasoning_effort"] = "low";
  doc["max_completion_tokens"] = 120;

  JsonArray messages = doc["messages"].to<JsonArray>();

  JsonObject sys = messages.add<JsonObject>();
  sys["role"] = "system";
  String fullSysPrompt = SYSTEM_PROMPT;
  if (activeLang == LANG_ES) {
    fullSysPrompt += " Active language: Spanish. Reply naturally in Spanish (dry, concise TARS style). "
                     "If the user asks to switch to English, reply in English and append [LANG:en].";
  } else {
    fullSysPrompt += " Active language: English. Reply naturally in English. "
                     "If the user speaks Spanish or asks for Spanish, reply in Spanish and append [LANG:es].";
  }
  fullSysPrompt += buildLiveTelemetryPrompt();
  sys["content"] = fullSysPrompt;

  for (int i = 0; i < historyCount; i++) {
    JsonObject msg = messages.add<JsonObject>();
    msg["role"] = history[i].role;
    msg["content"] = history[i].content;
  }

  String requestBody;
  serializeJson(doc, requestBody);

  Serial.printf("[LLM] History=%d | Internal Heap=%u bytes | PSRAM=%u bytes\n",
                historyCount,
                heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                ESP.getFreePsram());

  awaitingGroqResponse = true;
  unsigned long tLlmPost0 = millis();
  int httpCode = http.POST(requestBody);
  trace.llmHdrMs = millis() - tLlmPost0;
  String assistantReply = "";

  if (httpCode == HTTP_CODE_OK) {
    if (awaitingGroqResponse) {
      unsigned long elapsed = millis() - queryEndTime;
      Serial.printf("[End->Groq Headers] %lu ms (tls=%lu hdr=%lu)\n",
                    elapsed, trace.llmTlsMs, trace.llmHdrMs);
      awaitingGroqResponse = false;
    }

    unsigned long tLlmBody0 = millis();
    String payload = http.getString();
    trace.llmBodyMs = millis() - tLlmBody0;
    JsonDocument responseDoc(&psramJsonAllocator);
    DeserializationError err = deserializeJson(responseDoc, payload);
    if (!err) {
      trace.groqQueueMs  = responseDoc["usage"]["queue_time"].as<float>() * 1000.0f;
      trace.groqPromptMs = responseDoc["usage"]["prompt_time"].as<float>() * 1000.0f;
      trace.groqCompMs   = responseDoc["usage"]["completion_time"].as<float>() * 1000.0f;
      trace.groqTokens   = responseDoc["usage"]["completion_tokens"].as<int>();
      uint32_t promptTok = responseDoc["usage"]["prompt_tokens"].as<uint32_t>();
      uint32_t compTok   = responseDoc["usage"]["completion_tokens"].as<uint32_t>();

      String remReqStr = http.header("x-ratelimit-remaining-requests");
      String limReqStr = http.header("x-ratelimit-limit-requests");
      String remTokStr = http.header("x-ratelimit-remaining-tokens");
      String limTokStr = http.header("x-ratelimit-limit-tokens");
      int remReq = (remReqStr.length() > 0) ? remReqStr.toInt() : -1;
      int limReq = (limReqStr.length() > 0) ? limReqStr.toInt() : -1;
      int remTok = (remTokStr.length() > 0) ? remTokStr.toInt() : -1;
      int limTok = (limTokStr.length() > 0) ? limTokStr.toInt() : -1;
      recordLlmUsage(promptTok, compTok, remReq, limReq, remTok, limTok);
      Serial.printf("[GROQ QUOTA] ReqRem=%d/%d | TokRem=%d/%d | SessTok=%u\n",
                    remReq, limReq, remTok, limTok, (unsigned int)usageStats.llmSessionTok);

      const char* response_text = responseDoc["choices"][0]["message"]["content"];
      if (response_text && strlen(response_text) > 0) {
        assistantReply = String(response_text);
        Serial.print("Groq Response: ");
        Serial.println(assistantReply);
        addToHistory("assistant", assistantReply);
      } else {
        Serial.println("[LLM] Warning: Empty content in Groq response.");
      }
    } else {
      Serial.printf("[LLM] JSON parse error: %s\n", err.c_str());
    }
  } else {
    Serial.printf("[LLM] Groq request failed, HTTP code: %d\n", httpCode);
    Serial.println(http.getString());
    if (httpCode == 402 || httpCode == 429) {
      char msg[80];
      snprintf(msg, sizeof(msg), "Groq credit/rate limit hit (HTTP %d)!", httpCode);
      const char* spoken = (activeLang == LANG_ES)
          ? "Aviso. Se alcanz\xC3\xB3 el l\xC3\xADmite de cuota de Groq."
          : "Heads up. Groq rate or credit limit reached.";
      triggerCreditAlert("GROQ LIMIT!", msg, true, spoken);
    }
    tlsClient.stop();
  }

  http.end();
  tlsClient.stop(); // Free Groq TLS before reusing tlsClient for Deepgram Aura-2
  Serial.println("--------------------------\n");

  BotCommands cmds = extractBotCommands(assistantReply);
  if (cmds.lang == "es" || cmds.lang == "spanish" || cmds.lang == "espanol") {
    setActiveLanguage(LANG_ES, "LLM tag");
  } else if (cmds.lang == "en" || cmds.lang == "english" || cmds.lang == "ingles") {
    setActiveLanguage(LANG_EN, "LLM tag");
  }
  if (cmds.face.length() > 0) {
    applyVisualCommands(cmds.face, "");
  }
  detectVoiceSfxFallback(prompt, cmds);

  if (assistantReply.length() > 0) {
    recordTtsUsage(assistantReply.length());
    displayFaceStartSpeech("TARS", assistantReply.c_str());
    playTTS(assistantReply);
  }
  if (cmds.sfx.length() > 0) {
    playLittleFsSfx(cmds.sfx);
  }

  if (pendingGoodbye) {
    Serial.println("Goodbye detected. Disconnecting WiFi and entering deep sleep...");
    delay(100);
    pauseDeepgramWSS();
    WiFi.disconnect(true);
    delay(200);
    esp_deep_sleep_start();
  }

  if (pendingRadio) {
    runSomaFMRadio(pendingRadioStation);
    return;
  }

  if (pendingSleep) {
    enterSleepMode(requestedScreensaver);
    return;
  }

  // Reconnect Deepgram WSS only if it was paused or dropped
  if (!wsActive) {
    resumeDeepgramWSS();
  }
  lastActivityMs = millis();
  currentState = STATE_LISTENING;
  displayFaceSetState(FACE_LISTENING);
}

static void queueFinalTranscript(String final_transcript, const char* triggerName) {
  final_transcript.trim();
  if (final_transcript.length() == 0) return;

  Serial.print("Final transcript: ");
  Serial.println(final_transcript);
  Serial.println("[Queueing speech for Groq]");
  Serial.println("--------------------------");
  trace.reset(triggerName);
  queryEndTime = trace.endpointMs;
  chunkCount = 1;

  String normalized = final_transcript;
  normalized.toLowerCase();
  normalized.trim();
  if (normalized.startsWith("goodbye")) {
    pendingGoodbye = true;
  }

  // Bilingual auto-detect + explicit EN/ES voice toggle
  if (!detectExplicitLanguageSwitch(final_transcript)) {
    if (utteranceEsHits > utteranceEnHits ||
        (utteranceEsHits == 0 && utteranceEnHits == 0 && hasSpanishLexicalCue(final_transcript))) {
      setActiveLanguage(LANG_ES, "auto-detect");
    } else if (utteranceEnHits > utteranceEsHits) {
      setActiveLanguage(LANG_EN, "auto-detect");
    }
  }
  utteranceEsHits = 0;
  utteranceEnHits = 0;

  pendingPrompt = final_transcript;
  hasPendingPrompt = true;
}

// =============================================================================
// DEEPGRAM WEBSOCKET EVENT HANDLER
// =============================================================================
void webSocketEvent(WStype_t type, uint8_t* payload, size_t length) {
  switch (type) {
    case WStype_DISCONNECTED:
      Serial.println("[WSS] Deepgram WebSocket Disconnected.");
      if (wsActive && WiFi.status() == WL_CONNECTED && currentState == STATE_LISTENING) {
        dgConsecDisconnects++;
        if (dgConsecDisconnects == DG_WSS_REJECT_ALERT_COUNT) {
          triggerCreditAlert("DG CREDITS?",
                             "Deepgram WSS rejected! Out of credits?",
                             true);
        }
      }
      break;

    case WStype_CONNECTED: {
      dgConsecDisconnects = 0;
      clearCreditAlertIfPrefix("DG CREDITS");
      Serial.printf("[WSS] Deepgram WebSocket Connected: %s\n", (const char*)payload);
      Serial.println("[WSS] Sending StartRequest...");
      String startReq = buildStartRequest();
      webSocket.sendTXT(startReq);

      if (bootGreetingPending) {
        bootGreetingPending = false;
        trace.reset("boot");
        queryEndTime = trace.endpointMs;
        pendingPrompt = "System boot complete. Please respond with a short greeting like 'I'm here.'";
        hasPendingPrompt = true;
      } else {
        displayFaceSetTransientStatus("Deepgram connected!", 3000);
      }
      break;
    }

    case WStype_TEXT: {
      if (currentState != STATE_LISTENING || isSpeaking) return;
      JsonDocument doc(&psramJsonAllocator);
      DeserializationError err = deserializeJson(doc, payload, length);
      if (err) {
        Serial.printf("[WSS] deserializeJson() failed: %s\n", err.c_str());
        return;
      }

      const char* message_type = doc["type"];
      if (!message_type) return;

      if (strcmp(message_type, "Results") == 0) {
        const char* transcript = doc["channel"]["alternatives"][0]["transcript"];
        bool is_final = doc["is_final"].as<bool>();
        bool speech_final = doc["speech_final"].as<bool>();

        if (transcript && strlen(transcript) > 0) {
          lastActivityMs = millis();
          String current = String(transcript);
          if (is_final) {
            chunkCount++;
            committedTranscript += current + " ";
            interimTranscript = "";

            // Track Deepgram Nova-3 multilingual per-chunk / per-word language tags
            JsonArray langs = doc["channel"]["alternatives"][0]["languages"];
            if (!langs.isNull()) {
              for (JsonVariant lv : langs) {
                const char* lc = lv.as<const char*>();
                if (lc && strncmp(lc, "es", 2) == 0) utteranceEsHits += 2;
                else if (lc && strncmp(lc, "en", 2) == 0) utteranceEnHits += 2;
              }
            }
            JsonArray words = doc["channel"]["alternatives"][0]["words"];
            if (!words.isNull()) {
              for (JsonObject wObj : words) {
                const char* wl = wObj["language"];
                if (wl && strncmp(wl, "es", 2) == 0) utteranceEsHits++;
                else if (wl && strncmp(wl, "en", 2) == 0) utteranceEnHits++;
              }
            }

            String liveText = committedTranscript;
            liveText.trim();
            displayFaceSetCaption("YOU", liveText.c_str());
            if (DEBUG_FINALS) {
              Serial.printf("[chunk=%d] [is_final=TRUE speech_final=%s] committed: \"%s\"\n",
                            chunkCount, speech_final ? "TRUE" : "FALSE", transcript);
            }
          } else {
            interimTranscript = current;
            String liveText = committedTranscript + interimTranscript;
            liveText.trim();
            displayFaceSetCaption("YOU", liveText.c_str());
            if (DEBUG_FINALS) {
              Serial.printf("[chunk=%d] [is_final=FALSE] interim: \"%s\"\n", chunkCount, transcript);
            }
          }
        }

        // Fast endpointing: trigger immediately on speech_final (400 ms pause)
        if (speech_final && committedTranscript.length() > 0 && !hasPendingPrompt) {
          Serial.printf("[%lu ms] [speech_final]\n", millis());
          String final_transcript = committedTranscript;
          committedTranscript = "";
          interimTranscript = "";
          queueFinalTranscript(final_transcript, "speech_final");
        }
      } else if (strcmp(message_type, "UtteranceEnd") == 0) {
        Serial.printf("[%lu ms] [UtteranceEnd]\n", millis());

        if (!hasPendingPrompt) {
          String final_transcript = committedTranscript;
          if (interimTranscript.length() > 0) {
            final_transcript += interimTranscript;
          }
          committedTranscript = "";
          interimTranscript = "";
          queueFinalTranscript(final_transcript, "UtteranceEnd");
        } else {
          committedTranscript = "";
          interimTranscript = "";
        }
      }
      break;
    }

    case WStype_ERROR:
      Serial.printf("[WSS] WebSocket Error: %s\n", (const char*)payload);
      break;

    default:
      break;
  }
}

// =============================================================================
// I2S MICROPHONE & SPEAKER INITIALIZATION
// =============================================================================
void configureI2S() {
  i2s_config_t mic_config = {
    .mode = (i2s_mode_t)(I2S_MODE_MASTER | I2S_MODE_RX),
    .sample_rate = SAMPLE_RATE,
    .bits_per_sample = I2S_BITS_PER_SAMPLE_32BIT,
    .channel_format = I2S_CHANNEL_FMT_ONLY_LEFT,
    .communication_format = I2S_COMM_FORMAT_STAND_I2S,
    .intr_alloc_flags = ESP_INTR_FLAG_LEVEL1,
    .dma_buf_count = 8,
    .dma_buf_len = BUFFER_SIZE,
    .use_apll = false,
    .tx_desc_auto_clear = false,
    .fixed_mclk = 0
  };

  i2s_pin_config_t pin_config = {
    .bck_io_num = I2S_MIC_SCK,
    .ws_io_num = I2S_MIC_WS,
    .data_out_num = I2S_PIN_NO_CHANGE,
    .data_in_num = I2S_MIC_SD
  };

  esp_err_t err = i2s_driver_install(I2S_MIC_PORT, &mic_config, 0, NULL);
  if (err != ESP_OK) {
    Serial.printf("[I2S MIC] Driver install failed: %d\n", err);
    return;
  }
  err = i2s_set_pin(I2S_MIC_PORT, &pin_config);
  if (err != ESP_OK) {
    Serial.printf("[I2S MIC] Pin config failed: %d\n", err);
  }
}

void configureI2S_TX() {
  i2s_config_t tx_config = {
    .mode = (i2s_mode_t)(I2S_MODE_MASTER | I2S_MODE_TX),
    .sample_rate = DEFAULT_TTS_RATE,
    .bits_per_sample = I2S_BITS_PER_SAMPLE_16BIT,
    .channel_format = I2S_CHANNEL_FMT_ONLY_LEFT,
    .communication_format = I2S_COMM_FORMAT_STAND_I2S,
    .intr_alloc_flags = ESP_INTR_FLAG_LEVEL1,
    .dma_buf_count = 12,
    .dma_buf_len = 512,
    .use_apll = false,
    .tx_desc_auto_clear = true,
    .fixed_mclk = 0
  };

  esp_err_t err = i2s_driver_install(I2S_SPEAKER_PORT, &tx_config, 0, NULL);
  if (err != ESP_OK) {
    Serial.printf("[I2S SPK] Driver install failed: %d\n", err);
    return;
  }

  i2s_pin_config_t pin_config = {
    .bck_io_num = I2S_SPEAKER_SCK,
    .ws_io_num = I2S_SPEAKER_WS,
    .data_out_num = I2S_SPEAKER_SD,
    .data_in_num = I2S_PIN_NO_CHANGE
  };

  err = i2s_set_pin(I2S_SPEAKER_PORT, &pin_config);
  if (err != ESP_OK) {
    Serial.printf("[I2S SPK] Pin config failed: %d\n", err);
    return;
  }

  err = i2s_set_clk(I2S_SPEAKER_PORT, DEFAULT_TTS_RATE, I2S_BITS_PER_SAMPLE_16BIT, I2S_CHANNEL_MONO);
  if (err != ESP_OK) {
    Serial.printf("[I2S SPK] Clock config failed: %d\n", err);
  }
  i2s_zero_dma_buffer(I2S_SPEAKER_PORT);
  Serial.println("[I2S SPK] Speaker I2S Configured.");
}

static void playChimeNote(float freqHz, int durationMs, float amplitude) {
  const int sampleRate = DEFAULT_TTS_RATE;
  int totalSamples = (sampleRate * durationMs) / 1000;
  int fadeSamples = sampleRate / 50; // 20 ms smooth fade-in/out
  float phaseInc = 2.0f * 3.14159265f * freqHz / (float)sampleRate;
  float phase = 0.0f;

  int16_t buf[240];
  int written = 0;
  while (written < totalSamples) {
    int n = totalSamples - written;
    if (n > 240) n = 240;
    for (int i = 0; i < n; i++) {
      int idx = written + i;
      float env = 1.0f;
      if (idx < fadeSamples) env = (float)idx / (float)fadeSamples;
      else if (idx > totalSamples - fadeSamples) env = (float)(totalSamples - idx) / (float)fadeSamples;
      buf[i] = (int16_t)(sinf(phase) * amplitude * env);
      phase += phaseInc;
      if (phase >= 2.0f * 3.14159265f) phase -= 2.0f * 3.14159265f;
    }
    size_t bw = 0;
    i2s_write(I2S_SPEAKER_PORT, buf, n * sizeof(int16_t), &bw, portMAX_DELAY);
    written += n;
  }
}

void playTestTone() {
  Serial.println("[TEST] Playing 3-note startup chime (C5 -> E5 -> G5)...");
  i2s_set_clk(I2S_SPEAKER_PORT, DEFAULT_TTS_RATE, I2S_BITS_PER_SAMPLE_16BIT, I2S_CHANNEL_MONO);
  playChimeNote(523.25f, 200, 8500.0f);
  playChimeNote(659.25f, 200, 8500.0f);
  playChimeNote(783.99f, 280, 8500.0f);
  drainSpeakerDMA();
  Serial.println("[TEST] Startup chime finished.");
}

// =============================================================================
// SETUP & MAIN LOOP
// =============================================================================
void setup() {
  Serial.begin(115200);
  delay(1000);
  Serial.println("\n--- Real-Time STT->LLM->TTS Bot (Track A Hardened) ---");

  if (!initPSRAMBuffers()) {
    Serial.println("FATAL: Failed to allocate audio/HTTP buffers! Halting.");
    while (true) { delay(1000); }
  }

  displayFaceInit();
  displayFaceSetState(FACE_BOOT);
  displayFaceSetStatus("Mounting LittleFS...");
  sfxInit();
  displayFaceSetStatus("Connecting Wi-Fi...");

  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false); // Disable Wi-Fi modem sleep to prevent 100-300ms streaming stalls
  registerWifiNetworks();
  Serial.print("Connecting to Wi-Fi (WiFiMulti)...");
  int wifiAttempt = 0;
  while (wifiMulti.run(5000) != WL_CONNECTED && wifiAttempt < 4) {
    Serial.print(".");
    wifiAttempt++;
    delay(250);
  }

  if (WiFi.status() != WL_CONNECTED) {
    displayFaceSetStatus("Wi-Fi failed! Rebooting...");
    Serial.println("\nWiFi failed! Restarting...");
    ESP.restart();
  }
  Serial.println(" Connected!");
  Serial.printf("SSID: %s | IP: %s | RSSI: %d dBm\n",
                WiFi.SSID().c_str(), WiFi.localIP().toString().c_str(), WiFi.RSSI());

  // Start async NTP real-time clock sync (US Eastern Time; adjusts DST automatically)
  configTzTime("EST5EDT,M3.2.0,M11.1.0", "pool.ntp.org", "time.nist.gov");
  initUsageMetadata();
  displayFaceSetStatus("Checking credits...");
  fetchDeepgramBalance();

  displayFaceSetStatus("Starting audio...");
  configureI2S();
  Serial.println("I2S Microphone Configured.");

  configureI2S_TX();
  playTestTone();
  flushMicDMA();

  webSocket.onEvent(webSocketEvent);
  webSocket.setReconnectInterval(1000);
  webSocket.enableHeartbeat(30000, 3000, 2);

  pinMode(WAKE_BUTTON_PIN, INPUT_PULLUP);
  displayFaceSetStatus("Connecting Deepgram...");
  lastActivityMs = millis();
  currentState = STATE_LISTENING;
  displayFaceSetState(FACE_LISTENING);
  resumeDeepgramWSS();
}

void loop() {
  if (wsActive) {
    webSocket.loop();
  }

  // Play queued alert chime + verbal TTS warning outside WebSocket/HTTP callbacks
  if (pendingAlertChime && !isSpeaking && !hasPendingPrompt && !bootGreetingPending &&
      currentState != STATE_SLEEP) {
    pendingAlertChime = false;
    String speechToSpeak = pendingAlertSpeech;
    pendingAlertSpeech = "";

    char savedBadge[24];
    strncpy(savedBadge, usageStats.creditAlertBadge, sizeof(savedBadge) - 1);
    savedBadge[sizeof(savedBadge) - 1] = '\0';

    playLittleFsSfx("chime_alert");

    if (speechToSpeak.length() > 0 && WiFi.status() == WL_CONNECTED) {
      displayFaceStartSpeech("ALERT", speechToSpeak.c_str());
      playTTS(speechToSpeak);
    } else if (usageStats.creditAlertActive && savedBadge[0]) {
      char restoreMsg[64];
      snprintf(restoreMsg, sizeof(restoreMsg), "Low/out of API credits (%s)!", savedBadge);
      displayFaceSetCaption("ALERT", restoreMsg);
    }
  }

  // Process queued prompt outside WebSocket event callback (single-TLS sequencing)
  if (hasPendingPrompt) {
    String promptToRun = pendingPrompt;
    pendingPrompt = "";
    hasPendingPrompt = false;
    sendToGroq(promptToRun);
    return;
  }

  // SLEEP MODE: Deepgram WSS is disconnected ($0 STT spend).
  // Monitor onboard B button + local offline mic energy for voice/clap wake.
  if (currentState == STATE_SLEEP) {
    if (digitalRead(WAKE_BUTTON_PIN) == LOW) {
      delay(30); // simple debounce
      if (digitalRead(WAKE_BUTTON_PIN) == LOW) {
        wakeFromSleep("B button");
        return;
      }
    }

    size_t bytes_read = 0;
    esp_err_t err = i2s_read(I2S_MIC_PORT,
                             (void*)psramMicRaw32,
                             BUFFER_SIZE * sizeof(int32_t),
                             &bytes_read,
                             portMAX_DELAY);
    if (err == ESP_OK && bytes_read > 0) {
      size_t samples_read = bytes_read / sizeof(int32_t);
      int64_t meanSum = 0;
      for (size_t i = 0; i < samples_read; i++) {
        meanSum += (psramMicRaw32[i] >> 8);
      }
      int32_t mean24 = (int32_t)(meanSum / (int64_t)samples_read);

      long sum = 0;
      for (size_t i = 0; i < samples_read; i++) {
        int32_t centered24 = (psramMicRaw32[i] >> 8) - mean24;
        int32_t scaled16 = centered24 >> 5;
        if (scaled16 > 32767) scaled16 = 32767;
        else if (scaled16 < -32768) scaled16 = -32768;
        sum += abs(scaled16);
      }
      float avgLevel = (samples_read > 0) ? ((float)sum / (float)samples_read) : 0.0f;

      // Ignore the first 1.4s after entering sleep so INMP441 restart transients &
      // residual speaker reverb settle completely before arming voice/clap wake!
      unsigned long sleepAgeMs = millis() - sleepEnteredAtMs;
      if (sleepAgeMs < 1400) {
        if (sleepAgeMs > 400 && avgLevel < 1200.0f) {
          sleepNoiseFloor = sleepNoiseFloor * 0.85f + avgLevel * 0.15f;
        }
        sleepVoiceFrames = 0;
        sleepClapFrames = 0;
      } else {
        // Adapt ambient room noise floor slowly during quiet frames
        if (avgLevel < sleepNoiseFloor * 2.0f) {
          sleepNoiseFloor = sleepNoiseFloor * 0.96f + avgLevel * 0.04f;
          if (sleepNoiseFloor < 220.0f) sleepNoiseFloor = 220.0f;
        }

        float voiceThresh = (sleepNoiseFloor * 3.5f > 950.0f)  ? (sleepNoiseFloor * 3.5f) : 950.0f;
        float clapThresh  = (sleepNoiseFloor * 6.5f > 2400.0f) ? (sleepNoiseFloor * 6.5f) : 2400.0f;

        if (avgLevel > clapThresh) {
          sleepClapFrames++;
        } else {
          sleepClapFrames = 0;
        }

        if (avgLevel > voiceThresh) {
          sleepVoiceFrames++;
        } else if (sleepVoiceFrames > 0) {
          sleepVoiceFrames--;
        }

        if (sleepClapFrames >= 2) {
          wakeFromSleep("clap");
          return;
        }
        if (sleepVoiceFrames >= 6) {
          wakeFromSleep("voice");
          return;
        }
      }
    }

    static unsigned long lastSleepBucketMs = 0;
    if (millis() - lastSleepBucketMs >= 15000) {
      advanceUsageBucketsAndPublish();
      lastSleepBucketMs = millis();
    }
    return;
  }

  // Auto-reconnect / roam across known WiFiMulti networks if Wi-Fi drops while listening
  if (currentState == STATE_LISTENING && !isSpeaking && WiFi.status() != WL_CONNECTED) {
    if (millis() - lastWifiRetryMs >= 8000) {
      lastWifiRetryMs = millis();
      pauseDeepgramWSS();
      displayFaceSetStatus("Reconnecting Wi-Fi...");
      Serial.println("[WiFi] Connection lost — scanning known networks...");
      if (wifiMulti.run(5000) == WL_CONNECTED) {
        Serial.printf("[WiFi] Reconnected: %s | IP: %s | RSSI: %d dBm\n",
                      WiFi.SSID().c_str(), WiFi.localIP().toString().c_str(), WiFi.RSSI());
        displayFaceSetStatus("Connecting Deepgram...");
        lastActivityMs = millis();
        resumeDeepgramWSS();
      }
    }
    delay(20);
    return;
  }

  // Automatic 2-minute inactivity sleep timer (jumps straight into a random screensaver)
  if (currentState == STATE_LISTENING && !isSpeaking && !hasPendingPrompt &&
      (millis() - lastActivityMs >= SLEEP_TIMEOUT_MS)) {
    enterSleepMode(-1);
    return;
  }

  // Invariant 5: Only capture mic audio when in LISTENING state and not speaking
  if (currentState == STATE_LISTENING && !isSpeaking && wsActive && webSocket.isConnected()) {
    size_t bytes_read = 0;
    esp_err_t err = i2s_read(I2S_MIC_PORT,
                             (void*)psramMicRaw32,
                             BUFFER_SIZE * sizeof(int32_t),
                             &bytes_read,
                             portMAX_DELAY);

    if (err == ESP_OK && bytes_read > 0) {
      size_t samples_read = bytes_read / sizeof(int32_t);
      // Remove per-frame DC offset in 24-bit space, scale >> 13, and clamp to int16_t
      int64_t meanSum = 0;
      for (size_t i = 0; i < samples_read; i++) {
        meanSum += (psramMicRaw32[i] >> 8);
      }
      int32_t mean24 = (int32_t)(meanSum / (int64_t)samples_read);

      long sum = 0;
      for (size_t i = 0; i < samples_read; i++) {
        int32_t centered24 = (psramMicRaw32[i] >> 8) - mean24;
        int32_t scaled16 = centered24 >> 5; // net >> 13 from 32-bit I2S frame
        if (scaled16 > 32767) scaled16 = 32767;
        else if (scaled16 < -32768) scaled16 = -32768;
        int16_t sample = (int16_t)scaled16;
        psramMicPcm16[i] = sample;
        sum += abs(sample);
      }

      float avgLevel = (samples_read > 0) ? ((float)sum / (float)samples_read) : 0.0f;
      displayFaceSetMicLevel(avgLevel);

      static unsigned long lastAudioLog = 0;
      if (millis() - lastAudioLog > 2000 && samples_read > 0) {
        Serial.printf("[MIC] Audio level: %.1f (0=quiet, 100+=speaking)\n", avgLevel);
        lastAudioLog = millis();
      }

      webSocket.sendBIN((uint8_t*)psramMicPcm16, samples_read * sizeof(int16_t));

      // Accumulate streamed STT audio duration (~32 ms/frame) and publish once per second
      static float pendingSttSec = 0.0f;
      static unsigned long lastSttFlushMs = 0;
      pendingSttSec += (float)samples_read / (float)SAMPLE_RATE;
      if (millis() - lastSttFlushMs >= 1000) {
        recordSttAudioSec(pendingSttSec);
        pendingSttSec = 0.0f;
        lastSttFlushMs = millis();
      }
    }
  } else {
    static unsigned long lastIdleBucketMs = 0;
    if (millis() - lastIdleBucketMs >= 15000) {
      advanceUsageBucketsAndPublish();
      lastIdleBucketMs = millis();
    }
    delay(2);
  }
}
