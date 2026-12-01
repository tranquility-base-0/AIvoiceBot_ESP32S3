#pragma once

#include <Arduino.h>

// Display pinout (XIAO ESP32-S3 -> 1.69" 240x280 ST7789V2 4-wire SPI)
#define TFT_PIN_SCLK 1   // D0 (GPIO 1)
#define TFT_PIN_MOSI 2   // D1 (GPIO 2)
#define TFT_PIN_RST  3   // D2 (GPIO 3)
#define TFT_PIN_DC   43  // D6 (GPIO 43)
#define TFT_PIN_CS   44  // D7 (GPIO 44)

// Landscape orientation (280x240): 1 = normal landscape, 3 = flipped landscape,
// 0 / 2 = portrait (240x280)
#define TFT_ROTATION 1

enum FaceState {
  FACE_BOOT = 0,
  FACE_LISTENING,
  FACE_THINKING,
  FACE_SPEAKING,
  FACE_SLEEP
};

enum FaceProfile {
  PROFILE_TARS = 0,
  PROFILE_CAT,       // Kawaii Cat (body to text box, multi-expression dot eyes)
  PROFILE_BEAVER,    // Kawaii Bear / Beaver / Marmot (body to text box)
  PROFILE_SPONGEBOB, // SpongeBob
  PROFILE_BMO,       // BMO (Adventure Time mint-teal console face)
  PROFILE_JAKE,      // Jake the Dog (Adventure Time golden face + floppy jowls)
  PROFILE_CAPYBARA   // Chill Capybara with a tangerine perched on its head
};

enum ScreenMode {
  SCREEN_FACE = 0,
  SCREEN_INFO
};

// Stackable visual accessory bitflags
#define GEAR_NONE       0x00
#define GEAR_SUNGLASSES 0x01  // Ray-Ban Wayfarer RB2140
#define GEAR_HELMET     0x02  // Space Helmet (from space_helmet_eg.png)

// Rolling spend history for the cell-phone-style Info Screen plot (24 x 1-min buckets)
#define USAGE_HIST_BUCKETS 24

struct UsageTelemetry {
  // Provider & model metadata (auto-reflected on top bar & info screen)
  char sttProvider[16] = "Deepgram";
  char sttModel[20]    = "nova-3";
  char llmProvider[16] = "Groq";
  char llmModel[24]    = "gpt-oss-20b";
  char ttsProvider[16] = "Deepgram";
  char ttsModel[24]    = "aura-2-orion";

  // Unit pricing labels
  char sttCostUnit[14] = "$0.0052/m";
  char llmCostUnit[14] = "$0.08/1M";
  char ttsCostUnit[14] = "$0.03/1k";

  // Live balances / quotas
  float dgBalanceUsd   = -1.0f; // >= 0 when fetched from Deepgram /balances
  bool  dgBalanceKnown = false;
  int   llmReqRem      = -1;    // Groq x-ratelimit-remaining-requests (daily RPD)
  int   llmReqLimit    = -1;    // Groq x-ratelimit-limit-requests
  int   llmTokRem      = -1;    // Groq x-ratelimit-remaining-tokens (TPM)
  int   llmTokLimit    = -1;    // Groq x-ratelimit-limit-tokens

  // Critical low-credit / quota alert state
  bool creditAlertActive = false;
  char creditAlertBadge[24] = "";

  // Session usage & estimated USD spend
  float    sttAudioSec      = 0.0f;
  float    sttSessionUsd    = 0.0f;
  float    sttRatePerMin    = 0.0f; // active audio sec/min

  uint32_t llmPromptTok     = 0;
  uint32_t llmCompTok       = 0;
  uint32_t llmSessionTok    = 0;
  float    llmSessionUsd    = 0.0f;
  float    llmTokPerMin     = 0.0f;

  uint32_t ttsSessionChars  = 0;
  float    ttsSessionUsd    = 0.0f;
  float    ttsCharsPerMin   = 0.0f;

  // 24 rolling 1-minute buckets in micro-dollars (1e-6 USD) per segment
  float histSttMicroUsd[USAGE_HIST_BUCKETS] = {0};
  float histLlmMicroUsd[USAGE_HIST_BUCKETS] = {0};
  float histTtsMicroUsd[USAGE_HIST_BUCKETS] = {0};
};

// Initializes ST7789V2 + PSRAM framebuffer sprite and starts low-priority Core 0 render task.
bool displayFaceInit();

void displayFaceSetState(FaceState state);
// -1=random, 0=starfield, 1=pong, 2=invaders, 3=geom, 4=penrose, 5=tron cycles, 6=asteroids, 7=dancing goose
void displayFaceSetScreensaver(int saverIndex);
void displayFaceSetProfile(FaceProfile profile);
void displayFaceSetScreen(ScreenMode mode);
void displayFaceSetGear(uint8_t gearBit, bool enabled);
void displayFaceClearGear();
void displayFaceSetStatus(const char* statusText);
void displayFaceSetTransientStatus(const char* statusText, unsigned long durationMs);
void displayFaceSetCaption(const char* speakerTag, const char* text);
void displayFaceStartSpeech(const char* speakerTag, const char* fullText);
void displayFaceSetSpeechProgress(size_t playedBytes, size_t totalBytes, bool downloadDone, uint32_t sampleRate);
void displayFaceSetMicLevel(float level);
void displayFaceSetSpeakLevel(float level);
void displayFaceUpdateUsage(const UsageTelemetry& usage);
