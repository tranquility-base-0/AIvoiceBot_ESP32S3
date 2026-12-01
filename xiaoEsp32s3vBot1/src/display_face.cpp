#include "display_face.h"
#include "helmet_sprite.h"
#include "goose_sprite.h"
#include "wayfarer_sprite.h"

#include <LovyanGFX.hpp>
#include <WiFi.h>
#include <math.h>
#include <string.h>
#include <time.h>

// =============================================================================
// LOVYANGFX ST7789V2 (240x280 IPS, 20 px Y-offset, 4-wire SPI2)
// =============================================================================
class LGFX_ST7789V2 : public lgfx::LGFX_Device {
  lgfx::Panel_ST7789 _panel;
  lgfx::Bus_SPI      _bus;

public:
  LGFX_ST7789V2() {
    {
      auto cfg = _bus.config();
      cfg.spi_host    = SPI2_HOST;
      cfg.spi_mode    = 0;
      cfg.freq_write  = 40000000;
      cfg.freq_read   = 16000000;
      cfg.spi_3wire   = true;
      cfg.use_lock    = true;
      cfg.dma_channel = SPI_DMA_CH_AUTO;
      cfg.pin_sclk    = TFT_PIN_SCLK;
      cfg.pin_mosi    = TFT_PIN_MOSI;
      cfg.pin_miso    = -1;
      cfg.pin_dc      = TFT_PIN_DC;
      _bus.config(cfg);
      _panel.setBus(&_bus);
    }
    {
      auto cfg = _panel.config();
      cfg.pin_cs           = TFT_PIN_CS;
      cfg.pin_rst          = TFT_PIN_RST;
      cfg.pin_busy         = -1;
      cfg.panel_width      = 240;
      cfg.panel_height     = 280;
      cfg.offset_x         = 0;
      cfg.offset_y         = 20;
      cfg.offset_rotation  = 0;
      cfg.dummy_read_pixel = 8;
      cfg.dummy_read_bits  = 1;
      cfg.readable         = false;
      cfg.invert           = true;
      cfg.rgb_order        = false;
      cfg.dlen_16bit       = false;
      cfg.bus_shared       = false;
      _panel.config(cfg);
    }
    setPanel(&_panel);
  }
};

static LGFX_ST7789V2 tft;
static LGFX_Sprite canvas(&tft);
static bool displayReady = false;

// =============================================================================
// THREAD-SAFE UI STATE
// =============================================================================
static portMUX_TYPE uiMux = portMUX_INITIALIZER_UNLOCKED;

struct UiSharedState {
  FaceState state = FACE_BOOT;
  FaceProfile profile = PROFILE_TARS;
  ScreenMode screen = SCREEN_FACE;
  uint8_t gearMask = GEAR_NONE;
  int sleepStartSaver = 0;
  unsigned long sleepEnterMs = 0;
  char speaker[12] = "SYS";
  char caption[512] = "Booting TARS...";
  unsigned long captionExpireMs = 0;
  bool isSyncedSpeech = false;
  uint32_t speechGen = 0;
  size_t speechPlayedBytes = 0;
  size_t speechTotalBytes = 0;
  bool speechDownloadDone = false;
  uint32_t speechSampleRate = 16000;
  float micLevel = 0.0f;
  float speakLevel = 0.0f;
  UsageTelemetry usage;
};
static UiSharedState uiShared;

void displayFaceSetState(FaceState state) {
  portENTER_CRITICAL(&uiMux);
  if (state == FACE_SLEEP && uiShared.state != FACE_SLEEP) {
    uiShared.sleepEnterMs = millis();
  }
  uiShared.state = state;
  portEXIT_CRITICAL(&uiMux);
}

#define NUM_SCREENSAVERS 8

void displayFaceSetScreensaver(int saverIndex) {
  portENTER_CRITICAL(&uiMux);
  uiShared.sleepStartSaver = (saverIndex >= 0 && saverIndex < NUM_SCREENSAVERS)
                                 ? saverIndex
                                 : (int)(esp_random() % NUM_SCREENSAVERS);
  uiShared.sleepEnterMs = millis();
  portEXIT_CRITICAL(&uiMux);
}

void displayFaceSetProfile(FaceProfile profile) {
  portENTER_CRITICAL(&uiMux);
  uiShared.profile = profile;
  portEXIT_CRITICAL(&uiMux);
}

void displayFaceSetScreen(ScreenMode mode) {
  portENTER_CRITICAL(&uiMux);
  uiShared.screen = mode;
  portEXIT_CRITICAL(&uiMux);
}

void displayFaceSetGear(uint8_t gearBit, bool enabled) {
  portENTER_CRITICAL(&uiMux);
  if (enabled) uiShared.gearMask |= gearBit;
  else         uiShared.gearMask &= (uint8_t)(~gearBit);
  portEXIT_CRITICAL(&uiMux);
}

void displayFaceClearGear() {
  portENTER_CRITICAL(&uiMux);
  uiShared.gearMask = GEAR_NONE;
  portEXIT_CRITICAL(&uiMux);
}

void displayFaceSetStatus(const char* statusText) {
  if (!statusText) return;
  portENTER_CRITICAL(&uiMux);
  uiShared.isSyncedSpeech = false;
  uiShared.captionExpireMs = 0;
  strncpy(uiShared.speaker, "SYS", sizeof(uiShared.speaker) - 1);
  uiShared.speaker[sizeof(uiShared.speaker) - 1] = '\0';
  strncpy(uiShared.caption, statusText, sizeof(uiShared.caption) - 1);
  uiShared.caption[sizeof(uiShared.caption) - 1] = '\0';
  portEXIT_CRITICAL(&uiMux);
}

void displayFaceSetTransientStatus(const char* statusText, unsigned long durationMs) {
  if (!statusText) return;
  portENTER_CRITICAL(&uiMux);
  uiShared.isSyncedSpeech = false;
  uiShared.captionExpireMs = millis() + durationMs;
  strncpy(uiShared.speaker, "SYS", sizeof(uiShared.speaker) - 1);
  uiShared.speaker[sizeof(uiShared.speaker) - 1] = '\0';
  strncpy(uiShared.caption, statusText, sizeof(uiShared.caption) - 1);
  uiShared.caption[sizeof(uiShared.caption) - 1] = '\0';
  portEXIT_CRITICAL(&uiMux);
}

void displayFaceSetCaption(const char* speakerTag, const char* text) {
  if (!text) return;
  portENTER_CRITICAL(&uiMux);
  uiShared.isSyncedSpeech = false;
  uiShared.captionExpireMs = 0;
  if (speakerTag && speakerTag[0] != '\0') {
    strncpy(uiShared.speaker, speakerTag, sizeof(uiShared.speaker) - 1);
    uiShared.speaker[sizeof(uiShared.speaker) - 1] = '\0';
  }
  strncpy(uiShared.caption, text, sizeof(uiShared.caption) - 1);
  uiShared.caption[sizeof(uiShared.caption) - 1] = '\0';
  portEXIT_CRITICAL(&uiMux);
}

void displayFaceStartSpeech(const char* speakerTag, const char* fullText) {
  if (!fullText) return;
  portENTER_CRITICAL(&uiMux);
  uiShared.isSyncedSpeech = true;
  uiShared.captionExpireMs = 0;
  uiShared.speechGen++;
  uiShared.speechPlayedBytes = 0;
  uiShared.speechTotalBytes = 0;
  uiShared.speechDownloadDone = false;
  uiShared.speechSampleRate = 16000;
  if (speakerTag && speakerTag[0] != '\0') {
    strncpy(uiShared.speaker, speakerTag, sizeof(uiShared.speaker) - 1);
    uiShared.speaker[sizeof(uiShared.speaker) - 1] = '\0';
  }
  strncpy(uiShared.caption, fullText, sizeof(uiShared.caption) - 1);
  uiShared.caption[sizeof(uiShared.caption) - 1] = '\0';
  portEXIT_CRITICAL(&uiMux);
}

void displayFaceSetSpeechProgress(size_t playedBytes, size_t totalBytes, bool downloadDone, uint32_t sampleRate) {
  portENTER_CRITICAL(&uiMux);
  uiShared.speechPlayedBytes = playedBytes;
  uiShared.speechTotalBytes = totalBytes;
  uiShared.speechDownloadDone = downloadDone;
  if (sampleRate >= 8000 && sampleRate <= 48000) {
    uiShared.speechSampleRate = sampleRate;
  }
  portEXIT_CRITICAL(&uiMux);
}

void displayFaceSetMicLevel(float level) {
  portENTER_CRITICAL(&uiMux);
  uiShared.micLevel = level;
  portEXIT_CRITICAL(&uiMux);
}

void displayFaceSetSpeakLevel(float level) {
  portENTER_CRITICAL(&uiMux);
  uiShared.speakLevel = level;
  portEXIT_CRITICAL(&uiMux);
}

void displayFaceUpdateUsage(const UsageTelemetry& usage) {
  portENTER_CRITICAL(&uiMux);
  uiShared.usage = usage;
  portEXIT_CRITICAL(&uiMux);
}

// =============================================================================
// ANIMATION STATE & HELPERS
// =============================================================================
struct EyeAnimState {
  float lookX = 0.0f;
  float lookY = 0.0f;
  float targetX = 0.0f;
  float targetY = 0.0f;
  float eyeH = 62.0f;
  float targetH = 62.0f;
  float eyeW = 54.0f;
  float targetW = 54.0f;
  float smoothMic = 0.0f;
  float smoothSpeak = 0.0f;

  bool blinking = false;
  unsigned long blinkStartMs = 0;
  unsigned long nextBlinkMs = 2200;
  unsigned long nextGlanceMs = 1500;

  uint32_t lastSpeechGen = 0;
  float speechProgress = 0.0f;
  int cachedRssi = -100;
  unsigned long lastRssiPollMs = 0;

  // Occasional expressive eye overrides for Cat & Bear/Beaver
  // 0=default black dots, 1="> <", 2="^ ^", 3="- -", 4="@ @", 5="o o", 6=shiny anime, 7=Ren&Stimpy
  int altEyeStyle = 0;
  unsigned long altEyeUntilMs = 0;
  unsigned long nextAltEyeMs = 6500;
};
static EyeAnimState anim;

static inline float lerpF(float a, float b, float t) {
  return a + (b - a) * t;
}

static inline uint16_t rgb565(uint8_t r, uint8_t g, uint8_t b) {
  return tft.color565(r, g, b);
}

static void drawWifiBars(int x, int y, int rssi) {
  int bars = 0;
  if (WiFi.status() == WL_CONNECTED) {
    if (rssi > -55) bars = 4;
    else if (rssi > -68) bars = 3;
    else if (rssi > -80) bars = 2;
    else bars = 1;
  }
  uint16_t activeCol = (bars >= 3) ? rgb565(0, 230, 150)
                     : (bars == 2) ? rgb565(255, 195, 40)
                                   : rgb565(255, 75, 75);
  uint16_t dimCol = rgb565(45, 58, 76);

  for (int i = 0; i < 4; i++) {
    int bh = 4 + i * 3;
    int bx = x + i * 5;
    int by = y + (13 - bh);
    canvas.fillRect(bx, by, 3, bh, (i < bars) ? activeCol : dimCol);
  }
}

static void drawStatusBar(const UiSharedState& st, int w, uint16_t barBg) {
  const int yTop = 8;

  uint16_t dotCol = rgb565(255, 185, 45);
  const char* label = "BOOT";
  switch (st.state) {
    case FACE_BOOT:      dotCol = rgb565(255, 185, 45); label = "BOOT"; break;
    case FACE_LISTENING: dotCol = rgb565(0, 225, 255);  label = "LISTEN"; break;
    case FACE_THINKING:  dotCol = rgb565(255, 190, 40); label = "THINK"; break;
    case FACE_SPEAKING:  dotCol = rgb565(35, 245, 165); label = "SPEAK"; break;
  }

  // Dark pill backdrop so top bar remains crisp even on bright SpongeBob / Ghibli backgrounds
  bool alertOn = st.usage.creditAlertActive;
  bool alertPulse = alertOn && (((millis() / 450) & 1) == 0);
  uint16_t pillBg = alertPulse ? rgb565(68, 12, 16) : barBg;
  canvas.fillRoundRect(18, 4, w - 36, 20, 8, pillBg);
  if (alertOn) {
    canvas.drawRoundRect(18, 4, w - 36, 20, 8, alertPulse ? rgb565(255, 75, 75) : rgb565(180, 45, 45));
  }

  canvas.fillCircle(28, yTop + 6, 4, alertOn ? rgb565(255, 65, 65) : dotCol);
  canvas.setTextFont(2);
  canvas.setTextSize(1);
  canvas.setTextColor(rgb565(220, 234, 248), pillBg);
  canvas.setTextDatum(top_left);
  canvas.drawString(label, 37, yTop - 1);

  // Full provider name (e.g., "Groq 994/d") or pulsing low-credit alert badge
  char statBuf[40];
  if (alertOn && st.usage.creditAlertBadge[0]) {
    snprintf(statBuf, sizeof(statBuf), "! %s", st.usage.creditAlertBadge);
    canvas.setTextColor(alertPulse ? rgb565(255, 225, 95) : rgb565(255, 105, 95), pillBg);
  } else {
    const char* prov = st.usage.llmProvider[0] ? st.usage.llmProvider : "LLM";
    if (st.usage.llmReqRem >= 0 && st.usage.llmReqLimit > 0) {
      if (st.usage.llmReqRem >= 1000) {
        snprintf(statBuf, sizeof(statBuf), "%s %.1fk/d", prov, st.usage.llmReqRem / 1000.0f);
      } else {
        snprintf(statBuf, sizeof(statBuf), "%s %d/d", prov, st.usage.llmReqRem);
      }
    } else if (st.usage.llmTokRem >= 0) {
      if (st.usage.llmTokRem >= 1000) {
        snprintf(statBuf, sizeof(statBuf), "%s %.1fk", prov, st.usage.llmTokRem / 1000.0f);
      } else {
        snprintf(statBuf, sizeof(statBuf), "%s %d", prov, st.usage.llmTokRem);
      }
    } else {
      snprintf(statBuf, sizeof(statBuf), "%s", prov);
    }
    canvas.setTextColor(rgb565(165, 192, 220), pillBg);
  }

  canvas.setTextDatum(top_right);
  canvas.drawString(statBuf, w - 48, yTop - 1);

  drawWifiBars(w - 43, yTop, anim.cachedRssi);
}

// Normalize UTF-8 Spanish accents & typographic punctuation to crisp 7-bit ASCII
// for LovyanGFX TextFont(2), while keeping full UTF-8 intact for Deepgram TTS.
static void sanitizeCaptionUtf8(const char* src, char* dst, size_t dstSize) {
  if (!dst || dstSize == 0) return;
  size_t out = 0;
  const unsigned char* s = (const unsigned char*)src;
  while (*s && out + 1 < dstSize) {
    unsigned char c = *s++;
    if (c < 0x80) {
      dst[out++] = (char)c;
    } else if (c == 0xC2 && *s) {
      unsigned char c2 = *s++;
      if (c2 == 0xA1 || c2 == 0xBF) {
        // Omit inverted Spanish punctuation (¡ ¿) on compact 2-line caption card
      } else if (c2 == 0xA0) {
        dst[out++] = ' ';
      }
    } else if (c == 0xC3 && *s) {
      unsigned char c2 = *s++;
      char rep = 0;
      switch (c2) {
        case 0x80: case 0x81: case 0x82: case 0x83: case 0x84: rep = 'A'; break;
        case 0x88: case 0x89: case 0x8A: case 0x8B: rep = 'E'; break;
        case 0x8C: case 0x8D: case 0x8E: case 0x8F: rep = 'I'; break;
        case 0x91: rep = 'N'; break;
        case 0x92: case 0x93: case 0x94: case 0x95: case 0x96: rep = 'O'; break;
        case 0x99: case 0x9A: case 0x9B: case 0x9C: rep = 'U'; break;
        case 0xA0: case 0xA1: case 0xA2: case 0xA3: case 0xA4: rep = 'a'; break;
        case 0xA8: case 0xA9: case 0xAA: case 0xAB: rep = 'e'; break;
        case 0xAC: case 0xAD: case 0xAE: case 0xAF: rep = 'i'; break;
        case 0xB1: rep = 'n'; break;
        case 0xB2: case 0xB3: case 0xB4: case 0xB5: case 0xB6: rep = 'o'; break;
        case 0xB9: case 0xBA: case 0xBB: case 0xBC: rep = 'u'; break;
        default: break;
      }
      if (rep) dst[out++] = rep;
    } else if (c == 0xE2 && s[0] == 0x80 && s[1]) {
      unsigned char c3 = s[1];
      s += 2;
      if (c3 == 0x93 || c3 == 0x94) dst[out++] = '-';
      else if (c3 == 0x98 || c3 == 0x99) dst[out++] = '\'';
      else if (c3 == 0x9C || c3 == 0x9D) dst[out++] = '"';
      else if (c3 == 0xA6 && out + 3 < dstSize) {
        dst[out++] = '.'; dst[out++] = '.'; dst[out++] = '.';
      }
    } else if ((c & 0xE0) == 0xC0 && *s) {
      s += 1;
    } else if ((c & 0xF0) == 0xE0 && s[0] && s[1]) {
      s += 2;
    } else if ((c & 0xF8) == 0xF0 && s[0] && s[1] && s[2]) {
      s += 3;
    }
  }
  dst[out] = '\0';
}

static void drawWrappedCaption(const UiSharedState& st, int w, int h) {
  const int cardX = 18;
  const int cardY = h - 62;
  const int cardW = w - 36;
  const int cardH = 52;

  uint16_t cardBg = rgb565(14, 21, 33);
  uint16_t borderCol = (st.state == FACE_SPEAKING) ? rgb565(24, 125, 92)
                     : (st.state == FACE_THINKING) ? rgb565(135, 100, 26)
                                                   : rgb565(28, 62, 92);
  canvas.fillRoundRect(cardX, cardY, cardW, cardH, 12, cardBg);
  canvas.drawRoundRect(cardX, cardY, cardW, cardH, 12, borderCol);

  static char rawFull[540];
  static char full[540];
  bool expired = (st.captionExpireMs > 0 && (long)(millis() - st.captionExpireMs) >= 0);
  if (expired || st.caption[0] == '\0') {
    snprintf(rawFull, sizeof(rawFull), "Listening...");
  } else if (strcmp(st.speaker, "SYS") == 0) {
    snprintf(rawFull, sizeof(rawFull), "%s", st.caption);
  } else {
    snprintf(rawFull, sizeof(rawFull), "%s: %s", st.speaker, st.caption);
  }
  sanitizeCaptionUtf8(rawFull, full, sizeof(full));

  canvas.setTextFont(2);
  canvas.setTextSize(1);
  canvas.setTextDatum(top_left);

  const int maxPx = cardW - 18;
  const int textX = cardX + 9;
  const int line1Y = cardY + 7;
  const int line2Y = cardY + 26;

  const int MAX_LINES = 24;
  static String lines[MAX_LINES];
  static int lineEndChar[MAX_LINES];
  int lineCount = 0;
  int totalChars = 0;
  String cur = "";
  const char* p = full;

  while (*p && lineCount < MAX_LINES) {
    while (*p == ' ' || *p == '\n' || *p == '\r') p++;
    if (!*p) break;
    const char* wordStart = p;
    while (*p && *p != ' ' && *p != '\n' && *p != '\r') p++;
    String word = String(wordStart).substring(0, p - wordStart);

    String candidate = (cur.length() == 0) ? word : (cur + " " + word);
    if (canvas.textWidth(candidate.c_str()) <= maxPx) {
      cur = candidate;
    } else {
      if (cur.length() > 0) {
        totalChars += cur.length();
        lines[lineCount] = cur;
        lineEndChar[lineCount] = totalChars;
        lineCount++;
        cur = word;
      } else {
        totalChars += word.length();
        lines[lineCount] = word;
        lineEndChar[lineCount] = totalChars;
        lineCount++;
        cur = "";
      }
    }
  }
  if (cur.length() > 0 && lineCount < MAX_LINES) {
    totalChars += cur.length();
    lines[lineCount] = cur;
    lineEndChar[lineCount] = totalChars;
    lineCount++;
  }

  int startIdx = 0;
  int highlightLine = -1;

  if (st.isSyncedSpeech && lineCount > 0) {
    if (anim.lastSpeechGen != st.speechGen) {
      anim.lastSpeechGen = st.speechGen;
      anim.speechProgress = 0.0f;
    }

    float targetProg = 0.0f;
    if (st.speechPlayedBytes > 0) {
      float bytesPerSec = (float)(st.speechSampleRate > 0 ? st.speechSampleRate : 16000) * 2.0f;
      float dmaLeadBytes = bytesPerSec * 0.30f;
      float audibleBytes = (float)st.speechPlayedBytes - dmaLeadBytes;
      if (audibleBytes < 0.0f) audibleBytes = 0.0f;

      if (st.speechDownloadDone && st.speechTotalBytes > 0) {
        targetProg = audibleBytes / (float)st.speechTotalBytes;
      } else {
        size_t textLen = strlen(st.caption);
        float estSec = (textLen > 12) ? ((float)textLen / 15.5f) : 1.0f;
        float estTotalBytes = estSec * bytesPerSec;
        if ((float)st.speechTotalBytes > estTotalBytes) {
          estTotalBytes = (float)st.speechTotalBytes;
        }
        targetProg = audibleBytes / estTotalBytes;
        if (targetProg > 0.92f) targetProg = 0.92f;
      }
      if (targetProg < 0.0f) targetProg = 0.0f;
      if (targetProg > 1.0f) targetProg = 1.0f;
    }

    if (targetProg > anim.speechProgress) {
      anim.speechProgress = lerpF(anim.speechProgress, targetProg, 0.35f);
    }

    int targetChar = (int)(anim.speechProgress * (float)totalChars);
    int activeLine = 0;
    for (int i = 0; i < lineCount; i++) {
      activeLine = i;
      if (targetChar <= lineEndChar[i]) {
        break;
      }
    }

    if (lineCount <= 2) {
      startIdx = 0;
    } else if (activeLine >= lineCount - 1) {
      startIdx = lineCount - 2;
    } else {
      startIdx = activeLine;
    }
    highlightLine = activeLine;

    if (st.state == FACE_SPEAKING) {
      int barMaxW = cardW - 24;
      int barW = (int)(anim.speechProgress * (float)barMaxW);
      canvas.fillRect(cardX + 12, cardY + cardH - 4, barMaxW, 2, rgb565(24, 42, 56));
      if (barW > 0) {
        canvas.fillRect(cardX + 12, cardY + cardH - 4, barW, 2, rgb565(36, 248, 170));
      }
    }
  } else {
    startIdx = (lineCount > 2) ? (lineCount - 2) : 0;
  }

  uint16_t brightCol = (st.state == FACE_SPEAKING || st.isSyncedSpeech) ? rgb565(200, 255, 232)
                     : (st.state == FACE_THINKING)                      ? rgb565(255, 232, 170)
                                                                        : rgb565(218, 236, 252);
  uint16_t softCol   = rgb565(120, 168, 154);

  if (startIdx < lineCount) {
    uint16_t c1 = (highlightLine >= 0 && startIdx != highlightLine) ? softCol : brightCol;
    canvas.setTextColor(c1, cardBg);
    canvas.drawString(lines[startIdx].c_str(), textX, line1Y);
  }
  if (startIdx + 1 < lineCount) {
    uint16_t c2 = (highlightLine >= 0 && (startIdx + 1) != highlightLine) ? softCol : brightCol;
    canvas.setTextColor(c2, cardBg);
    canvas.drawString(lines[startIdx + 1].c_str(), textX, line2Y);
  }
}

// =============================================================================
// ACCESSORIES: RAY-BAN ORIGINAL WAYFARER RB2140 & SPACE SUIT HELMET
// =============================================================================
static void drawWayfarerOverlay(int centerX, int eyeCenterY, bool inHelmet, float t) {
  const uint16_t colFrame = rgb565(18, 20, 24);    // Glossy jet-black acetate
  const uint16_t colBevel = rgb565(88, 96, 110);   // Specular acetate edge highlight
  const uint16_t colLens  = rgb565(22, 44, 34);    // Classic Ray-Ban G-15 dark green-grey
  const uint16_t colSheen = rgb565(48, 82, 68);    // Subtle G-15 glass reflection
  const uint16_t colSilver = rgb565(232, 238, 246); // Signature horizontal oval rivets & logo
  const uint16_t colGlint = rgb565(152, 214, 194); // Live diagonal lens glint sweep

  // Periodic animated glint sweep strictly clipped to G-15 lens pixels (idx 3 & 4)
  float cycle = fmodf(t, 3.8f);
  bool doSweep = (cycle < 0.72f);
  int sweepPos = doSweep ? (-20 + (int)((cycle / 0.72f) * (WAYFARER_SPRITE_W + 40))) : -999;

  if (!inHelmet) {
    const int ox = centerX - (WAYFARER_SPRITE_W / 2);
    const int oy = eyeCenterY - WAYFARER_CENTER_Y + 4;
    const int W = canvas.width();
    const int H = canvas.height();
    const int rowBytes = WAYFARER_SPRITE_W / 2;

    for (int y = 0; y < WAYFARER_SPRITE_H; y++) {
      int sy = oy + y;
      if (sy < 24 || sy >= H - 62) continue;
      const int rowOff = y * rowBytes;
      for (int bx = 0; bx < rowBytes; bx++) {
        uint8_t packed = pgm_read_byte(&WAYFARER_SPRITE_4BPP[rowOff + bx]);
        if (packed == 0) continue;
        for (int k = 0; k < 2; k++) {
          uint8_t px = (k == 0) ? (packed & 0x0F) : (packed >> 4);
          if (px == 0) continue;
          int x = bx * 2 + k;
          int sx = ox + x;
          if (sx < 0 || sx >= W) continue;

          uint16_t c = colFrame;
          if (px == 2) {
            c = colBevel;
          } else if (px == 3 || px == 4) {
            int diag = x - (y / 2);
            if (doSweep && diag >= sweepPos && diag <= sweepPos + 7) {
              c = colGlint;
            } else {
              c = (px == 4) ? colSheen : colLens;
            }
          } else if (px == 5) {
            c = colSilver;
          }
          canvas.drawPixel(sx, sy, c);
        }
      }
    }
  } else {
    // Scaled-down RB2140 (0.60x) cleanly fitting inside the clear Space Suit visor!
    const int dstW = (WAYFARER_SPRITE_W * 60) / 100;
    const int dstH = (WAYFARER_SPRITE_H * 60) / 100;
    const int ox = 140 - dstW / 2;
    const int oy = HELMET_VISOR_CY - (WAYFARER_CENTER_Y * 60) / 100 + 2;
    const int rowBytes = WAYFARER_SPRITE_W / 2;

    for (int dy = 0; dy < dstH; dy++) {
      int sy = (dy * WAYFARER_SPRITE_H) / dstH;
      int rowOff = sy * rowBytes;
      for (int dx = 0; dx < dstW; dx++) {
        int sx = (dx * WAYFARER_SPRITE_W) / dstW;
        uint8_t packed = pgm_read_byte(&WAYFARER_SPRITE_4BPP[rowOff + (sx >> 1)]);
        uint8_t px = (sx & 1) ? (packed >> 4) : (packed & 0x0F);
        if (px == 0) continue;

        uint16_t c = colFrame;
        if (px == 2) c = colBevel;
        else if (px == 3 || px == 4) {
          int diag = sx - (sy / 2);
          c = (doSweep && diag >= sweepPos && diag <= sweepPos + 8) ? colGlint
                                                                    : ((px == 4) ? colSheen : colLens);
        } else if (px == 5) c = colSilver;
        canvas.drawPixel(ox + dx, oy + dy, c);
      }
    }
  }
}

// Crisp 2-bit transparent-visor overlay generated directly from space_helmet_eg.png
static void drawSpaceHelmetOverlay(int W) {
  const int ox = (W - HELMET_SPRITE_W) / 2;
  const int oy = 24;
  const uint16_t colInk   = rgb565(18, 20, 26);
  const uint16_t colGrey  = rgb565(132, 140, 152);
  const uint16_t colWhite = rgb565(248, 250, 252);

  int byteIdx = 0;
  for (int y = 0; y < HELMET_SPRITE_H; y++) {
    int sy = oy + y;
    for (int x = 0; x < HELMET_SPRITE_W; x += 4) {
      uint8_t packed = pgm_read_byte(&HELMET_SPRITE_2BPP[byteIdx++]);
      for (int k = 0; k < 4 && (x + k) < HELMET_SPRITE_W; k++) {
        uint8_t px = (packed >> (k * 2)) & 0x03;
        if (px == 0) continue; // Transparent visor window & exterior!
        uint16_t c = (px == 1) ? colInk : (px == 2) ? colGrey : colWhite;
        canvas.drawPixel(ox + x + k, sy, c);
      }
    }
  }
}

// =============================================================================
// KAWAII CAT, BEAR/BEAVER & SPONGEBOB (BODY-TO-TEXTBOX + EXPRESSIVE EYE ENGINE)
// =============================================================================
static inline bool binarySpeechMouthOpen(const UiSharedState& st, float t) {
  if (st.state != FACE_SPEAKING) return false;
  if (anim.smoothSpeak < 0.07f) return false;
  return (sinf(t * 17.0f) > -0.22f);
}

static void updateAltEyeMood(const UiSharedState& st, unsigned long nowMs) {
  if (anim.altEyeStyle != 0) {
    if (nowMs >= anim.altEyeUntilMs) {
      anim.altEyeStyle = 0;
      anim.nextAltEyeMs = nowMs + 6000 + (esp_random() % 7000);
    }
  } else if (st.state != FACE_BOOT && nowMs >= anim.nextAltEyeMs) {
    // Pick one of 9 occasional alternative eye styles for 2.3 - 3.6 seconds:
    // 1="> <", 2="^ ^", 3="- -", 4="@ @", 5="o o", 6=serious rotated-P,
    // 7=pondering off into distance, 8=cute shiny anime, 9=intensely earnest!
    int pick = (int)(esp_random() % 100);
    if (st.state == FACE_THINKING && pick < 55) {
      anim.altEyeStyle = (pick < 28) ? 7 : 6; // Pondering or serious rotated-P while thinking!
    } else if (pick < 14) {
      anim.altEyeStyle = 1; // "> <"
    } else if (pick < 28) {
      anim.altEyeStyle = 2; // "^ ^"
    } else if (pick < 40) {
      anim.altEyeStyle = 3; // "- -"
    } else if (pick < 50) {
      anim.altEyeStyle = 4; // "@ @"
    } else if (pick < 60) {
      anim.altEyeStyle = 5; // "o o"
    } else if (pick < 72) {
      anim.altEyeStyle = 6; // Serious (rotated P's)
    } else if (pick < 84) {
      anim.altEyeStyle = 7; // Pondering off into the distance
    } else if (pick < 92) {
      anim.altEyeStyle = 8; // Cute shiny anime (occasional)
    } else {
      anim.altEyeStyle = 9; // Intensely earnest manga eyes (occasional!)
    }
    anim.altEyeUntilMs = nowMs + 2300 + (esp_random() % 1300);
  }
}

// Shared eye renderer for Cat & Bear/Beaver:
// Default = simple solid black dots, occasionally switching to 7 line-drawn styles,
// cute shiny anime eyes, or intensely earnest dramatic eyes (intensely_earnest_eyes.png)!
static void drawCuteAnimalEyes(int centerX, int ey, int eyeSp, float blinkScale,
                               uint16_t inkCol, uint16_t furBg, float t, bool inHelmet) {
  int pxOff = (int)(anim.lookX * (inHelmet ? 0.35f : 0.25f));
  int pyOff = (int)(anim.lookY * 0.22f);

  // Brief blink turns dot eyes into crisp closed horizontal lines
  if (blinkScale < 0.32f && anim.altEyeStyle == 0) {
    for (int side = -1; side <= 1; side += 2) {
      int ex = centerX + side * eyeSp + pxOff;
      canvas.drawLine(ex - 7, ey + pyOff, ex + 7, ey + pyOff, inkCol);
      canvas.drawLine(ex - 7, ey + pyOff + 1, ex + 7, ey + pyOff + 1, inkCol);
    }
    return;
  }

  for (int side = -1; side <= 1; side += 2) {
    int ex = centerX + side * eyeSp + pxOff;
    int cy = ey + pyOff;

    switch (anim.altEyeStyle) {
      case 1: {
        // "> <" scrunched silly line-drawn eyes
        int tip = ex - side * 6;
        int out = ex + side * 6;
        for (int k = 0; k < 2; k++) {
          canvas.drawLine(out, cy - 6 + k, tip, cy + k, inkCol);
          canvas.drawLine(out, cy + 6 + k, tip, cy + k, inkCol);
        }
        break;
      }
      case 2: {
        // "^ ^" joyful curved kawaii arcs
        canvas.drawArc(ex, cy + 5, 7, 10, 200, 340, inkCol);
        break;
      }
      case 3: {
        // "- -" dry deadpan TARS horizontal slits
        canvas.fillRoundRect(ex - 8, cy - 1, 16, 3, 1, inkCol);
        break;
      }
      case 4: {
        // "@ @" dizzy spiral line eyes
        float spin = t * 6.0f * (float)side;
        int prevX = ex, prevY = cy;
        for (int step = 1; step <= 14; step++) {
          float ang = spin + step * 0.65f;
          float rad = step * 0.65f;
          int nx = ex + (int)(cosf(ang) * rad);
          int ny = cy + (int)(sinf(ang) * rad);
          canvas.drawLine(prevX, prevY, nx, ny, inkCol);
          prevX = nx; prevY = ny;
        }
        break;
      }
      case 5: {
        // "o o" surprised hollow line circles
        canvas.drawCircle(ex, cy, 7, inkCol);
        canvas.drawCircle(ex, cy, 6, inkCol);
        break;
      }
      case 6: {
        // Serious eyes — two "P"s rotated 90 degrees (flat top brow bar + clean hanging D-loop!)
        canvas.fillRect(ex - 11, cy - 4, 22, 3, inkCol);
        canvas.drawArc(ex - 2, cy - 1, 7, 9, 0, 180, inkCol);
        canvas.fillCircle(ex - 2, cy + 2, 4, inkCol);
        // Cleanly clip top above the flat rotated-P stem
        canvas.fillRect(ex - 11, cy - 10, 22, 6, furBg);
        canvas.fillRect(ex - 11, cy - 4, 22, 3, inkCol);
        break;
      }
      case 7: {
        // Pondering / gazing calmly off into the distance (far upper-right drift!)
        int gazeDir = ((anim.altEyeUntilMs / 1000) & 1) ? 1 : -1;
        // Relaxed upper & lower contemplative lid lines
        canvas.drawLine(ex - 10, cy - 4, ex + 10, cy - 4, inkCol);
        canvas.drawLine(ex - 10, cy - 3, ex + 10, cy - 3, inkCol);
        canvas.drawLine(ex - 9,  cy + 6, ex + 9,  cy + 6, inkCol);
        // Pupil tucked far to the distant corner
        int gx = ex + gazeDir * 5;
        canvas.fillCircle(gx, cy, 4, inkCol);
        canvas.fillRect(ex - 10, cy - 8, 20, 4, furBg);
        canvas.drawLine(ex - 10, cy - 4, ex + 10, cy - 4, inkCol);
        // Subtle slightly-raised pondering brow arc
        canvas.drawLine(ex - 7, cy - 10, ex + 7, cy - 11 - (side == gazeDir ? 1 : 0), inkCol);
        break;
      }
      case 8: {
        // Occasional cute shiny anime sparkle eyes!
        int rx = inHelmet ? 10 : 12;
        int ry = inHelmet ? 12 : 14;
        canvas.fillEllipse(ex, cy, rx, ry, rgb565(24, 22, 34));
        canvas.fillEllipse(ex, cy + ry / 2, rx - 4, 4, rgb565(92, 165, 245));
        canvas.fillCircle(ex - 4, cy - 5, 4, rgb565(255, 255, 255));
        canvas.fillCircle(ex + 4, cy + 3, 2, rgb565(255, 255, 255));
        canvas.drawPixel(ex - 5, cy + 4, rgb565(255, 255, 255));
        break;
      }
      case 9: {
        // Occasional Intensely Earnest Manga Eyes (inspired by intensely_earnest_eyes.png!)
        int ew = inHelmet ? 16 : 21;
        int eh = inHelmet ? 8  : 10;
        int xIn  = ex - side * ew;
        int xOut = ex + side * ew;
        int yIn  = cy + 3;
        int yOut = cy - 2;

        // Bright sclera almond shape
        canvas.fillTriangle(xIn, yIn, xOut, yOut, ex, cy - eh, rgb565(252, 252, 254));
        canvas.fillTriangle(xIn, yIn, xOut, yOut, ex, cy + eh, rgb565(252, 252, 254));
        canvas.fillEllipse(ex, cy, ew - 4, eh - 1, rgb565(252, 252, 254));

        // Detailed cool-steel iris tucked under upper lid + dark intense pupil + square window gleam!
        int ir = inHelmet ? 7 : 9;
        int ix = ex + (int)(anim.lookX * 0.15f);
        canvas.fillCircle(ix, cy, ir, rgb565(132, 146, 162));
        canvas.drawCircle(ix, cy, ir, inkCol);
        canvas.fillCircle(ix, cy, ir / 2, rgb565(16, 18, 24));
        // Classic manga square reflection highlight on upper-left of iris
        canvas.fillRect(ix - ir + 2, cy - 2, 4, 4, rgb565(255, 255, 255));
        canvas.drawPixel(ix + 3, cy + 2, rgb565(255, 255, 255));

        // Mask upper lid hood over top of iris
        canvas.fillTriangle(xIn - side * 2, yIn - 4, xOut + side * 2, yOut - 4, ex, cy - eh - 9, furBg);
        // Sculpted heavy upper lash line + double-eyelid crease + crisp lower lid
        for (int k = 0; k < 3; k++) {
          canvas.drawLine(xIn, yIn - 3 + k, ex, cy - eh + k, inkCol);
          canvas.drawLine(ex, cy - eh + k, xOut, yOut - 2 + k, inkCol);
        }
        canvas.drawLine(xIn, yIn + 1, ex, cy + eh, inkCol);
        canvas.drawLine(ex, cy + eh, xOut, yOut + 1, inkCol);
        // Subtle lower-lid crease line
        canvas.drawLine(ex - 7, cy + eh + 3, ex + 7, cy + eh + 2, rgb565(82, 72, 66));

        // Thick, intensely furrowed angled eyebrows knitted downward toward nose bridge!
        int bInX  = ex - side * (ew - 1);
        int bOutX = ex + side * (ew + 2);
        int bInY  = cy - eh - 3;
        int bOutY = cy - eh - 11;
        for (int k = 0; k < 5; k++) {
          canvas.drawLine(bInX, bInY - k, bOutX, bOutY - k, inkCol);
        }
        // Subtle knitted furrow shadow hatch between eyebrows
        canvas.drawLine(bInX - side * 2, bInY - 5, bInX + side * 2, bInY + 1, inkCol);
        break;
      }
      case 0:
      default: {
        // Default: ultra-clean solid black dot eyes!
        canvas.fillCircle(ex, cy, 7, inkCol);
        break;
      }
    }
  }
}

// 0. Kawaii Cat — warm beige/khaki coat, body extends seamlessly to top of caption box (y=178)!
static void drawKawaiiCatFace(const UiSharedState& st, int W, int centerX, int eyeCenterY,
                              float blinkScale, float t, bool inHelmet) {
  (void)W;
  uint16_t coatKhaki = rgb565(214, 196, 160); // Warm beige/khaki cat coat
  uint16_t inkBlk    = rgb565(24, 22, 26);
  uint16_t earPink   = rgb565(242, 164, 184);
  uint16_t blushPink = rgb565(244, 154, 174);
  uint16_t mouthPink = rgb565(228, 106, 134);

  if (inHelmet) {
    // Inside clear helmet visor: beige/khaki fur interior + moving eyes only (no mouth!)
    canvas.fillEllipse(140, HELMET_VISOR_CY, 56, 42, coatKhaki);
    drawCuteAnimalEyes(140, HELMET_VISOR_CY - 2, 24, blinkScale, inkBlk, coatKhaki, t, true);
    return;
  }

  // Seamless dome head + continuous plump cat body extending straight down to y = 178!
  const int bodyHalfW = 76;
  const int domeCy = 104;

  // Pointed cat ears rising smoothly from the upper dome
  for (int side = -1; side <= 1; side += 2) {
    int bx0 = centerX + side * 24;
    int bx1 = centerX + side * 66;
    int tipX = centerX + side * 56;
    int tipY = 34;
    canvas.fillTriangle(bx0, 72, bx1, 88, tipX, tipY, coatKhaki);
    canvas.drawLine(bx0, 72, tipX, tipY, inkBlk);
    canvas.drawLine(bx1, 88, tipX, tipY, inkBlk);
    canvas.drawLine(bx0 + side, 72, tipX + side, tipY, inkBlk);
    canvas.fillTriangle(bx0 + side * 9, 73, bx1 - side * 8, 84, tipX - side * 2, tipY + 13, earPink);
  }

  // Continuous dome + torso reaching all the way down to top of text box (y = 178)
  canvas.fillEllipse(centerX, domeCy, bodyHalfW + 2, 46, inkBlk);
  canvas.fillRect(centerX - bodyHalfW - 2, domeCy, (bodyHalfW + 2) * 2, 178 - domeCy, inkBlk);
  canvas.fillEllipse(centerX, domeCy, bodyHalfW, 44, coatKhaki);
  canvas.fillRect(centerX - bodyHalfW, domeCy, bodyHalfW * 2, 178 - domeCy, coatKhaki);

  const int ey = eyeCenterY + 10;
  drawCuteAnimalEyes(centerX, ey, 34, blinkScale, inkBlk, coatKhaki, t, false);

  // Rosy cheek blushes
  canvas.fillEllipse(centerX - 48, ey + 17, 10, 5, blushPink);
  canvas.fillEllipse(centerX + 48, ey + 17, 10, 5, blushPink);

  // Minimalist 2 whiskers per side
  for (int side = -1; side <= 1; side += 2) {
    int wx0 = centerX + side * 58;
    int wx1 = centerX + side * 84;
    canvas.drawLine(wx0, ey + 8,  wx1, ey + 4,  inkBlk);
    canvas.drawLine(wx0, ey + 16, wx1, ey + 19, inkBlk);
  }

  // Tiny pink nose + w smile (binary open/closed speech mouth)
  int my = ey + 14;
  canvas.fillCircle(centerX, my - 3, 3, earPink);
  if (binarySpeechMouthOpen(st, t)) {
    canvas.fillEllipse(centerX, my + 8, 9, 8, mouthPink);
    canvas.drawEllipse(centerX, my + 8, 9, 8, inkBlk);
  } else {
    canvas.drawArc(centerX - 6, my + 2, 5, 7, 20, 165, inkBlk);
    canvas.drawArc(centerX + 6, my + 2, 5, 7, 15, 160, inkBlk);
  }
}

// 1. Kawaii Bear / Beaver / Marmot — lighter warm brown coat, body extends to y=178!
static void drawBeaverFace(const UiSharedState& st, int W, int centerX, int eyeCenterY,
                           float blinkScale, float t, bool inHelmet) {
  (void)W;
  uint16_t furMain   = rgb565(184, 134, 88);  // Lighter warm caramel/cinnamon brown fur
  uint16_t furMuzzle = rgb565(242, 224, 194); // Soft cream snout/cheek patch
  uint16_t inkBlk    = rgb565(28, 20, 16);
  uint16_t earInner  = rgb565(228, 182, 152);
  uint16_t blushCol  = rgb565(242, 156, 146);
  uint16_t toothCol  = rgb565(252, 248, 232);

  if (inHelmet) {
    // Inside clear helmet visor: light brown fur interior + moving eyes only (no mouth!)
    canvas.fillEllipse(140, HELMET_VISOR_CY, 56, 42, furMain);
    drawCuteAnimalEyes(140, HELMET_VISOR_CY - 2, 23, blinkScale, inkBlk, furMain, t, true);
    return;
  }

  const int bodyHalfW = 78;
  const int domeCy = 106;

  // Cute small rounded bear/beaver ears on top of the dome
  for (int side = -1; side <= 1; side += 2) {
    int ex = centerX + side * 54;
    int ey = 62;
    canvas.fillCircle(ex, ey, 16, inkBlk);
    canvas.fillCircle(ex, ey, 14, furMain);
    canvas.fillCircle(ex, ey + 1, 8, earInner);
  }

  // Seamless dome head + plump woodland body extending straight down to y = 178!
  canvas.fillEllipse(centerX, domeCy, bodyHalfW + 2, 48, inkBlk);
  canvas.fillRect(centerX - bodyHalfW - 2, domeCy, (bodyHalfW + 2) * 2, 178 - domeCy, inkBlk);
  canvas.fillEllipse(centerX, domeCy, bodyHalfW, 46, furMain);
  canvas.fillRect(centerX - bodyHalfW, domeCy, bodyHalfW * 2, 178 - domeCy, furMain);

  // Soft cream muzzle + cheeks
  const int ey = eyeCenterY + 8;
  int muzY = ey + 24;
  canvas.fillEllipse(centerX, muzY + 2, 34, 21, furMuzzle);
  canvas.fillEllipse(centerX - 46, ey + 18, 9, 5, blushCol);
  canvas.fillEllipse(centerX + 46, ey + 18, 9, 5, blushCol);

  drawCuteAnimalEyes(centerX, ey, 32, blinkScale, inkBlk, furMain, t, false);

  // Broad cute nose
  canvas.fillEllipse(centerX, muzY - 8, 11, 7, inkBlk);
  canvas.fillEllipse(centerX - 3, muzY - 10, 3, 2, rgb565(175, 162, 152));

  // Binary open/closed mouth + cute twin buck teeth
  int mouthY = muzY + 5;
  if (binarySpeechMouthOpen(st, t)) {
    canvas.fillEllipse(centerX, mouthY + 8, 13, 10, rgb565(138, 38, 48));
    canvas.fillEllipse(centerX, mouthY + 12, 8, 4, rgb565(235, 118, 135));
    canvas.drawEllipse(centerX, mouthY + 8, 13, 10, inkBlk);
  }
  canvas.fillRoundRect(centerX - 8, mouthY - 1, 8, 10, 2, toothCol);
  canvas.fillRoundRect(centerX,     mouthY - 1, 8, 10, 2, toothCol);
  canvas.drawRoundRect(centerX - 8, mouthY - 1, 8, 10, 2, inkBlk);
  canvas.drawRoundRect(centerX,     mouthY - 1, 8, 10, 2, inkBlk);
  canvas.drawArc(centerX - 8, mouthY - 6, 7, 8, 25, 155, inkBlk);
  canvas.drawArc(centerX + 8, mouthY - 6, 7, 8, 25, 155, inkBlk);
}

// 2. SpongeBob Face — iconic yellow sponge, big blue eyes w/ 3 lashes, buck teeth, binary speech mouth!
static void drawSpongeBobFace(const UiSharedState& st, int W, int centerX, int eyeCenterY,
                              float blinkScale, float t, bool inHelmet) {
  uint16_t spongeYel = rgb565(248, 224, 48);
  uint16_t poreOlive = rgb565(184, 168, 32);
  uint16_t inkBlk    = rgb565(24, 24, 24);
  uint16_t irisBlue  = rgb565(42, 182, 248);
  uint16_t cheekRed  = rgb565(238, 94, 72);
  uint16_t mouthRed  = rgb565(156, 28, 42);
  uint16_t tonguePnk = rgb565(246, 130, 152);
  uint16_t white     = rgb565(255, 255, 255);

  if (inHelmet) {
    // Inside clear helmet visor: yellow sponge + big expressive eyes only (chin ring hides mouth!)
    canvas.fillEllipse(140, HELMET_VISOR_CY, 56, 42, spongeYel);
    const int eyeR = 19;
    const int eyeSp = 19;
    const int ey = HELMET_VISOR_CY - 2;
    int ry = (int)((float)eyeR * blinkScale);
    if (ry < 2) ry = 2;
    for (int side = -1; side <= 1; side += 2) {
      int ecx = 140 + side * eyeSp;
      canvas.drawLine(ecx - 7, ey - eyeR - 5, ecx - 5, ey - eyeR + 1, inkBlk);
      canvas.drawLine(ecx,     ey - eyeR - 6, ecx,     ey - eyeR + 1, inkBlk);
      canvas.drawLine(ecx + 7, ey - eyeR - 5, ecx + 5, ey - eyeR + 1, inkBlk);
      if (ry <= 4) {
        canvas.drawLine(ecx - eyeR + 3, ey, ecx + eyeR - 3, ey, inkBlk);
      } else {
        canvas.fillEllipse(ecx, ey, eyeR, ry, white);
        canvas.drawEllipse(ecx, ey, eyeR, ry, inkBlk);
        int px = ecx + (int)(anim.lookX * 0.35f);
        int py = ey + (int)(anim.lookY * 0.20f);
        canvas.fillCircle(px, py, 9, irisBlue);
        canvas.drawCircle(px, py, 9, inkBlk);
        canvas.fillCircle(px, py, 5, inkBlk);
        canvas.fillCircle(px - 2, py - 2, 2, white);
      }
    }
    return;
  }

  canvas.fillRoundRect(22, 28, W - 44, 146, 16, spongeYel);
  canvas.drawRoundRect(22, 28, W - 44, 146, 16, poreOlive);

  canvas.fillCircle(44,  52, 8, poreOlive);
  canvas.fillCircle(56,  72, 4, poreOlive);
  canvas.fillCircle(W - 44, 54, 7, poreOlive);
  canvas.fillCircle(W - 58, 76, 5, poreOlive);
  canvas.fillCircle(46,  146, 6, poreOlive);
  canvas.fillCircle(W - 46, 144, 7, poreOlive);

  const int eyeR = 25;
  const int eyeSp = eyeR - 2;
  const int ey = eyeCenterY - 4;
  int ry = (int)((float)eyeR * blinkScale);
  if (ry < 2) ry = 2;

  for (int side = -1; side <= 1; side += 2) {
    int ecx = centerX + side * eyeSp;
    canvas.drawLine(ecx - 10, ey - eyeR - 8, ecx - 7, ey - eyeR + 1, inkBlk);
    canvas.drawLine(ecx - 9,  ey - eyeR - 8, ecx - 6, ey - eyeR + 1, inkBlk);
    canvas.drawLine(ecx,      ey - eyeR - 10, ecx,    ey - eyeR + 1, inkBlk);
    canvas.drawLine(ecx + 1,  ey - eyeR - 10, ecx + 1, ey - eyeR + 1, inkBlk);
    canvas.drawLine(ecx + 10, ey - eyeR - 8, ecx + 7, ey - eyeR + 1, inkBlk);
    canvas.drawLine(ecx + 9,  ey - eyeR - 8, ecx + 6, ey - eyeR + 1, inkBlk);

    if (ry <= 4) {
      canvas.drawLine(ecx - eyeR + 3, ey, ecx + eyeR - 3, ey, inkBlk);
      canvas.drawLine(ecx - eyeR + 3, ey + 1, ecx + eyeR - 3, ey + 1, inkBlk);
    } else {
      canvas.fillEllipse(ecx, ey, eyeR, ry, white);
      canvas.drawEllipse(ecx, ey, eyeR, ry, inkBlk);
      int px = ecx + (int)(anim.lookX * 0.25f);
      int py = ey + (int)(anim.lookY * 0.18f);
      int ir = (ry > 14) ? 11 : (ry - 3);
      int pr = (ry > 10) ? 6  : (ry - 4);
      if (ir > 2) {
        canvas.fillCircle(px, py, ir, irisBlue);
        canvas.drawCircle(px, py, ir, inkBlk);
      }
      if (pr > 1) {
        canvas.fillCircle(px, py, pr, inkBlk);
        canvas.fillCircle(px - 3, py - 3, 2, white);
      }
    }
  }

  int chY = ey + eyeR + 2;
  for (int side = -1; side <= 1; side += 2) {
    int chx = centerX + side * 42;
    canvas.fillEllipse(chx, chY, 13, 8, spongeYel);
    canvas.drawArc(chx, chY, 11, 13, 195, 345, cheekRed);
    canvas.fillCircle(chx - 4, chY, 1, cheekRed);
    canvas.fillCircle(chx + 4, chY, 1, cheekRed);
    canvas.fillCircle(chx,     chY + 3, 1, cheekRed);
  }

  canvas.fillRoundRect(centerX - 6, ey + 12, 12, 16, 6, spongeYel);
  canvas.drawRoundRect(centerX - 6, ey + 12, 12, 16, 6, inkBlk);

  int mY = ey + 34;
  if (binarySpeechMouthOpen(st, t)) {
    canvas.fillEllipse(centerX, mY + 8, 28, 14, mouthRed);
    canvas.fillEllipse(centerX, mY + 15, 16, 6, tonguePnk);
    canvas.drawEllipse(centerX, mY + 8, 28, 14, inkBlk);
    canvas.fillRect(centerX - 30, mY - 9, 60, 12, spongeYel);
    canvas.drawLine(centerX - 28, mY + 3, centerX + 28, mY + 3, inkBlk);
  } else {
    canvas.drawArc(centerX, mY - 12, 26, 28, 32, 148, inkBlk);
    canvas.drawArc(centerX, mY - 11, 26, 28, 32, 148, inkBlk);
  }
  int toothY = binarySpeechMouthOpen(st, t) ? (mY + 3) : (mY + 11);
  canvas.fillRect(centerX - 13, toothY, 10, 9, white);
  canvas.drawRect(centerX - 13, toothY, 10, 9, inkBlk);
  canvas.fillRect(centerX + 3,  toothY, 10, 9, white);
  canvas.drawRect(centerX + 3,  toothY, 10, 9, inkBlk);

  canvas.fillRect(centerX - 44, 165, 88, 8, white);
  canvas.fillTriangle(centerX - 7, 165, centerX + 7, 165, centerX, 174, rgb565(220, 32, 32));
}

// 3. BMO (Adventure Time) — mint-seafoam LCD screen inside teal handheld bezel!
static void drawBmoFace(const UiSharedState& st, int W, int centerX, int eyeCenterY,
                        float blinkScale, float t, bool inHelmet) {
  uint16_t shellTeal  = rgb565(66, 172, 154);  // Classic BMO turquoise body
  uint16_t shellDark  = rgb565(38, 114, 102);  // Recessed screen bezel
  uint16_t lcdMint    = rgb565(186, 242, 212); // Bright pale seafoam-mint LCD
  uint16_t inkBlk     = rgb565(18, 34, 28);    // Deep retro LCD pixel ink
  uint16_t mouthDark  = rgb565(24, 94, 68);    // BMO's signature dark-green open mouth
  uint16_t tongueMint = rgb565(112, 218, 152); // BMO's bright green tongue
  uint16_t toothWht   = rgb565(246, 255, 248);

  if (inHelmet) {
    canvas.fillEllipse(140, HELMET_VISOR_CY, 56, 42, lcdMint);
    drawCuteAnimalEyes(140, HELMET_VISOR_CY - 2, 24, blinkScale, inkBlk, lcdMint, t, true);
    return;
  }

  // Outer BMO teal housing + recessed inner mint-seafoam LCD display
  canvas.fillRoundRect(14, 25, W - 28, 153, 14, shellTeal);
  canvas.drawRoundRect(14, 25, W - 28, 153, 14, shellDark);
  canvas.fillRoundRect(26, 34, W - 52, 128, 12, shellDark);
  canvas.fillRoundRect(30, 38, W - 60, 120, 10, lcdMint);

  // Subtle classic BMO bottom-strip console details (disk slot + yellow D-pad & colorful buttons)
  canvas.fillRoundRect(42, 166, 48, 5, 2, shellDark);                // Floppy/cassette slot
  canvas.fillCircle(104, 168, 3, rgb565(42, 112, 218));              // Little blue LED
  canvas.fillRect(W - 96, 166, 10, 4, rgb565(248, 214, 52));         // Tiny yellow D-pad horiz
  canvas.fillRect(W - 93, 163, 4, 10, rgb565(248, 214, 52));         // Tiny yellow D-pad vert
  canvas.fillCircle(W - 66, 168, 4, rgb565(235, 68, 92));            // Red A button
  canvas.fillCircle(W - 52, 168, 3, rgb565(62, 212, 116));           // Green B button

  // Classic BMO expressive pixel/dot eyes (shares the full cute/earnest/pondering eye engine!)
  const int ey = eyeCenterY - 2;
  drawCuteAnimalEyes(centerX, ey, 38, blinkScale, inkBlk, lcdMint, t, false);

  // Classic BMO smile or wide happy Adventure-Time green open speech mouth
  const int my = ey + 26;
  if (binarySpeechMouthOpen(st, t)) {
    canvas.fillRoundRect(centerX - 24, my - 4, 48, 26, 11, mouthDark);
    canvas.fillEllipse(centerX, my + 16, 16, 6, tongueMint);
    canvas.fillRect(centerX - 18, my - 3, 36, 5, toothWht);
    canvas.drawRoundRect(centerX - 24, my - 4, 48, 26, 11, inkBlk);
    canvas.drawRoundRect(centerX - 23, my - 3, 46, 24, 10, inkBlk);
  } else if (st.state == FACE_THINKING) {
    // Little curious BMO 'o' mouth when thinking
    canvas.drawCircle(centerX, my + 6, 7, inkBlk);
    canvas.drawCircle(centerX, my + 6, 6, inkBlk);
  } else {
    // Classic happy curved BMO smile
    canvas.drawArc(centerX, my - 10, 22, 24, 35, 145, inkBlk);
    canvas.drawArc(centerX, my - 9,  22, 24, 35, 145, inkBlk);
  }
}

// 4. Jake the Dog (Adventure Time) — golden-yellow coat, huge white-ringed eyes, floppy jowls!
static void drawJakeFace(const UiSharedState& st, int W, int centerX, int eyeCenterY,
                         float blinkScale, float t, bool inHelmet) {
  (void)W;
  uint16_t jakeGold  = rgb565(246, 186, 36);  // Signature Adventure Time Jake gold
  uint16_t jakeShade = rgb565(218, 152, 22);  // Warm ear/jowl shadow
  uint16_t inkBlk    = rgb565(24, 18, 12);
  uint16_t white     = rgb565(255, 255, 255);
  uint16_t mouthRed  = rgb565(142, 32, 42);
  uint16_t tonguePnk = rgb565(242, 122, 144);

  auto drawJakeEye = [&](int ex, int ey, int r) {
    int ry = (int)((float)r * blinkScale);
    if (ry < 2) ry = 2;
    if (ry <= 4) {
      canvas.drawLine(ex - r + 2, ey, ex + r - 2, ey, inkBlk);
      canvas.drawLine(ex - r + 2, ey + 1, ex + r - 2, ey + 1, inkBlk);
      canvas.drawLine(ex - r + 2, ey + 2, ex + r - 2, ey + 2, inkBlk);
    } else {
      // Jake's iconic thick black outer eye + bright white inner crescent!
      canvas.fillEllipse(ex, ey, r, ry, inkBlk);
      int px = ex + (int)(anim.lookX * 0.22f);
      int py = ey + (int)(anim.lookY * 0.16f);
      int wr = (r * 7) / 10;
      int wry = (ry * 7) / 10;
      if (wry < 2) wry = 2;
      canvas.fillEllipse(px - 2, py - 1, wr, wry, white);
      // Inner black pupil crescent that creates Jake's signature cartoon eye look
      int ir = (r * 46) / 100;
      int iry = (ry * 46) / 100;
      if (iry < 2) iry = 2;
      canvas.fillEllipse(px + 2, py + 1, ir, iry, inkBlk);
      canvas.fillCircle(px - wr / 2, py - wry / 2 + 1, 2, white);
    }
  };

  if (inHelmet) {
    canvas.fillEllipse(140, HELMET_VISOR_CY, 56, 42, jakeGold);
    drawJakeEye(140 - 22, HELMET_VISOR_CY - 2, 17);
    drawJakeEye(140 + 22, HELMET_VISOR_CY - 2, 17);
    return;
  }

  const int bodyHalfW = 78;
  const int domeCy = 98;

  // Floppy rounded Jake dog ears drooping softly on left & right sides
  for (int side = -1; side <= 1; side += 2) {
    int ex = centerX + side * (bodyHalfW + 8);
    canvas.fillRoundRect(ex - 16, 84, 32, 58, 14, inkBlk);
    canvas.fillRoundRect(ex - 14, 86, 28, 54, 12, jakeShade);
    canvas.fillRoundRect(ex - 12, 86, 24, 50, 11, jakeGold);
  }

  // Seamless dome head + body extending straight down to top of text box (y = 178)
  canvas.fillEllipse(centerX, domeCy, bodyHalfW + 2, 56, inkBlk);
  canvas.fillRect(centerX - bodyHalfW - 2, domeCy, (bodyHalfW + 2) * 2, 178 - domeCy, inkBlk);
  canvas.fillEllipse(centerX, domeCy, bodyHalfW, 54, jakeGold);
  canvas.fillRect(centerX - bodyHalfW, domeCy, bodyHalfW * 2, 178 - domeCy, jakeGold);

  // Huge signature Jake eyes
  const int ey = eyeCenterY - 2;
  drawJakeEye(centerX - 34, ey, 22);
  drawJakeEye(centerX + 34, ey, 22);

  // Open speech mouth tucked under his floppy jowls when talking
  int snoutY = ey + 24;
  bool mouthOpen = binarySpeechMouthOpen(st, t);
  int jowlLift = mouthOpen ? -3 : 0;
  if (mouthOpen) {
    canvas.fillEllipse(centerX, snoutY + 22, 22, 14, mouthRed);
    canvas.fillEllipse(centerX, snoutY + 29, 13, 6, tonguePnk);
    canvas.drawEllipse(centerX, snoutY + 22, 22, 14, inkBlk);
  } else {
    // Relaxed chill smile peeking under jowl arch
    canvas.drawArc(centerX, snoutY + 14, 14, 16, 28, 152, inkBlk);
    canvas.drawArc(centerX, snoutY + 15, 14, 16, 28, 152, inkBlk);
  }

  // Jake's iconic drooping horseshoe jowl snout framing the nose!
  int jy = snoutY + jowlLift;
  // Left & right drooping jowl lobes (black outline + gold fill)
  canvas.fillRoundRect(centerX - 42, jy - 8, 84, 24, 12, inkBlk);
  canvas.fillRoundRect(centerX - 42, jy + 2, 24, 28, 11, inkBlk);
  canvas.fillRoundRect(centerX + 18, jy + 2, 24, 28, 11, inkBlk);

  canvas.fillRoundRect(centerX - 40, jy - 6, 80, 20, 10, jakeGold);
  canvas.fillRoundRect(centerX - 40, jy + 2, 20, 26, 9,  jakeGold);
  canvas.fillRoundRect(centerX + 20, jy + 2, 20, 26, 9,  jakeGold);
  // Crisp inner bottom arch of the jowl flap
  canvas.drawLine(centerX - 20, jy + 14, centerX + 20, jy + 14, inkBlk);
  canvas.drawLine(centerX - 20, jy + 15, centerX + 20, jy + 15, inkBlk);

  // Plump glossy black Jake dog nose right in the center of the jowl arch
  canvas.fillEllipse(centerX, jy + 2, 13, 8, inkBlk);
  canvas.fillEllipse(centerX - 4, jy, 4, 2, rgb565(145, 138, 130));
}

// 5. Chill Capybara — warm toasted-brown body to y=178, serene zen eyes + tangerine on head!
static void drawCapybaraFace(const UiSharedState& st, int W, int centerX, int eyeCenterY,
                             float blinkScale, float t, bool inHelmet) {
  (void)W;
  uint16_t furMain   = rgb565(174, 134, 94);  // Warm sandy-chestnut capybara coat
  uint16_t furSnout  = rgb565(138, 98, 66);   // Deeper toasted-brown blocky muzzle
  uint16_t earInner  = rgb565(122, 82, 54);
  uint16_t inkBlk    = rgb565(32, 22, 16);
  uint16_t blushCol  = rgb565(228, 144, 132);
  uint16_t yuzuOrg   = rgb565(250, 148, 22);  // Classic Japanese hot-spring tangerine!
  uint16_t yuzuHi    = rgb565(255, 206, 92);
  uint16_t leafGrn   = rgb565(64, 192, 78);

  auto drawCapyEyes = [&](int cx, int cy, int sp, bool helmetMode) {
    if (anim.altEyeStyle != 0) {
      // Occasionally breaks out of zen into earnest / shiny / ^ ^ / pondering for comedy!
      drawCuteAnimalEyes(cx, cy, sp, blinkScale, inkBlk, furMain, t, helmetMode);
      return;
    }
    // Default Capybara signature: permanently unbothered half-lidded zen chill eyes!
    int wEye = helmetMode ? 12 : 16;
    for (int side = -1; side <= 1; side += 2) {
      int ex = cx + side * sp;
      if (blinkScale < 0.25f) {
        canvas.drawLine(ex - wEye, cy + 1, ex + wEye, cy + 1, inkBlk);
        canvas.drawLine(ex - wEye, cy + 2, ex + wEye, cy + 2, inkBlk);
      } else {
        // Calm horizontal heavy-lid line + tiny relaxed pupil tucked right underneath
        canvas.fillRect(ex - wEye, cy - 2, wEye * 2, 3, inkBlk);
        canvas.fillEllipse(ex + (int)(anim.lookX * 0.14f), cy + 2, 5, 3, inkBlk);
        canvas.fillRect(ex - wEye, cy - 6, wEye * 2, 4, furMain);
        canvas.fillRect(ex - wEye, cy - 2, wEye * 2, 3, inkBlk);
      }
    }
  };

  if (inHelmet) {
    canvas.fillEllipse(140, HELMET_VISOR_CY, 56, 42, furMain);
    drawCapyEyes(140, HELMET_VISOR_CY - 2, 24, true);
    return;
  }

  const int bodyHalfW = 82;
  const int crownY = 66;

  // Small, cute rounded capybara ears tucked neatly on top corners
  for (int side = -1; side <= 1; side += 2) {
    int ex = centerX + side * 58;
    int ey = crownY + 8;
    canvas.fillEllipse(ex, ey, 14, 11, inkBlk);
    canvas.fillEllipse(ex, ey, 12, 9, furMain);
    canvas.fillEllipse(ex, ey + 1, 7, 5, earInner);
  }

  // Iconic slightly flat-topped rectangular-dome capybara head + body extending to y = 178!
  canvas.fillRoundRect(centerX - bodyHalfW - 2, crownY - 2, (bodyHalfW + 2) * 2, 178 - crownY + 2, 34, inkBlk);
  canvas.fillRect(centerX - bodyHalfW - 2, crownY + 34, (bodyHalfW + 2) * 2, 178 - (crownY + 34), inkBlk);
  canvas.fillRoundRect(centerX - bodyHalfW, crownY, bodyHalfW * 2, 178 - crownY, 32, furMain);
  canvas.fillRect(centerX - bodyHalfW, crownY + 32, bodyHalfW * 2, 178 - (crownY + 32), furMain);

  // Signature orange yuzu / tangerine balanced serenely right on top of capybara's head!
  const int ty = crownY - 12;
  canvas.fillEllipse(centerX, ty, 19, 14, inkBlk);
  canvas.fillEllipse(centerX, ty, 17, 12, yuzuOrg);
  canvas.fillEllipse(centerX - 5, ty - 4, 5, 3, yuzuHi);
  canvas.fillRect(centerX - 1, ty - 17, 3, 6, rgb565(92, 62, 34));
  canvas.fillEllipse(centerX + 8, ty - 15, 7, 3, leafGrn);
  canvas.drawEllipse(centerX + 8, ty - 15, 7, 3, rgb565(34, 118, 44));

  // Unbothered zen eyes + gentle cheek blush
  const int ey = eyeCenterY + 6;
  drawCapyEyes(centerX, ey, 38, false);
  canvas.fillEllipse(centerX - 56, ey + 15, 9, 5, blushCol);
  canvas.fillEllipse(centerX + 56, ey + 15, 9, 5, blushCol);

  // Broad, adorably blocky capybara muzzle
  int muzY = ey + 28;
  canvas.fillRoundRect(centerX - 38, muzY - 18, 76, 40, 16, furSnout);
  canvas.drawRoundRect(centerX - 38, muzY - 18, 76, 40, 16, rgb565(98, 66, 42));

  // Angled cute capybara nostril slits
  for (int side = -1; side <= 1; side += 2) {
    int nx = centerX + side * 16;
    canvas.drawLine(nx - side * 4, muzY - 8, nx + side * 4, muzY - 4, inkBlk);
    canvas.drawLine(nx - side * 4, muzY - 7, nx + side * 4, muzY - 3, inkBlk);
    canvas.drawLine(nx - side * 4, muzY - 6, nx + side * 4, muzY - 2, inkBlk);
  }

  // Calm Y-snout mouth when idle, cute open oval mouth when speaking
  if (binarySpeechMouthOpen(st, t)) {
    canvas.fillEllipse(centerX, muzY + 10, 11, 8, rgb565(138, 42, 52));
    canvas.fillEllipse(centerX, muzY + 14, 7, 3, rgb565(232, 118, 134));
    canvas.drawEllipse(centerX, muzY + 10, 11, 8, inkBlk);
  } else {
    canvas.drawLine(centerX, muzY - 1, centerX, muzY + 8, inkBlk);
    canvas.drawLine(centerX + 1, muzY - 1, centerX + 1, muzY + 8, inkBlk);
    canvas.drawLine(centerX, muzY + 8, centerX - 11, muzY + 14, inkBlk);
    canvas.drawLine(centerX, muzY + 8, centerX + 11, muzY + 14, inkBlk);
    canvas.drawLine(centerX, muzY + 9, centerX - 11, muzY + 15, inkBlk);
    canvas.drawLine(centerX, muzY + 9, centerX + 11, muzY + 15, inkBlk);
  }
}

// =============================================================================
// SCREEN 1: ANIMATED FACE VIEW
// =============================================================================
static void drawFaceFrame(const UiSharedState& st, unsigned long nowMs) {
  const int W = canvas.width();
  const int H = canvas.height();
  const uint16_t bg = rgb565(6, 10, 18);
  canvas.fillScreen(bg);

  // Smooth audio reactivity
  float micNorm = st.micLevel / 900.0f;
  if (micNorm > 1.0f) micNorm = 1.0f;
  if (micNorm < 0.0f) micNorm = 0.0f;
  anim.smoothMic = lerpF(anim.smoothMic, micNorm, 0.25f);

  float spkNorm = st.speakLevel / 5500.0f;
  if (spkNorm > 1.0f) spkNorm = 1.0f;
  if (spkNorm < 0.0f) spkNorm = 0.0f;
  anim.smoothSpeak = lerpF(anim.smoothSpeak, spkNorm, 0.35f);

  float t = nowMs * 0.001f;
  uint16_t eyeMain = rgb565(25, 225, 255);
  uint16_t eyeGlow = rgb565(10, 82, 115);
  uint16_t eyeHi   = rgb565(195, 250, 255);

  switch (st.state) {
    case FACE_BOOT:
      anim.targetX = 0.0f;
      anim.targetY = 0.0f;
      anim.targetW = 54.0f;
      anim.targetH = 22.0f + 36.0f * (0.5f + 0.5f * sinf(t * 2.2f));
      eyeMain = rgb565(255, 190, 50);
      eyeGlow = rgb565(110, 75, 15);
      eyeHi   = rgb565(255, 240, 190);
      break;

    case FACE_LISTENING:
      if (nowMs >= anim.nextGlanceMs) {
        if (anim.smoothMic > 0.22f) {
          anim.targetX = 0.0f;
          anim.targetY = -2.0f;
        } else {
          int r = (int)(esp_random() % 7);
          if (r <= 2)      { anim.targetX = 0.0f;   anim.targetY = 0.0f; }
          else if (r == 3) { anim.targetX = -14.0f; anim.targetY = -3.0f; }
          else if (r == 4) { anim.targetX = 14.0f;  anim.targetY = -3.0f; }
          else if (r == 5) { anim.targetX = -8.0f;  anim.targetY = 5.0f; }
          else             { anim.targetX = 8.0f;   anim.targetY = -6.0f; }
        }
        anim.nextGlanceMs = nowMs + 1400 + (esp_random() % 2200);
      }
      anim.targetW = 54.0f + anim.smoothMic * 6.0f;
      anim.targetH = 62.0f + anim.smoothMic * 12.0f;
      eyeMain = rgb565(25, 228, 255);
      eyeGlow = rgb565(8, 86, 118);
      eyeHi   = rgb565(200, 252, 255);
      break;

    case FACE_THINKING:
      anim.targetX = sinf(t * 3.4f) * 18.0f;
      anim.targetY = -6.0f + cosf(t * 1.7f) * 3.0f;
      anim.targetW = 56.0f;
      anim.targetH = 44.0f;
      eyeMain = rgb565(255, 190, 42);
      eyeGlow = rgb565(120, 82, 14);
      eyeHi   = rgb565(255, 240, 195);
      break;

    case FACE_SPEAKING:
      anim.targetX = sinf(t * 1.8f) * 5.0f;
      anim.targetY = -4.0f - anim.smoothSpeak * 3.0f;
      anim.targetW = 56.0f + anim.smoothSpeak * 5.0f;
      anim.targetH = 56.0f + anim.smoothSpeak * 10.0f;
      eyeMain = rgb565(36, 248, 170);
      eyeGlow = rgb565(12, 102, 70);
      eyeHi   = rgb565(205, 255, 232);
      break;
  }

  // Natural blinking
  float blinkScale = 1.0f;
  if (st.state != FACE_BOOT) {
    if (!anim.blinking && nowMs >= anim.nextBlinkMs) {
      anim.blinking = true;
      anim.blinkStartMs = nowMs;
    }
    if (anim.blinking) {
      unsigned long elapsed = nowMs - anim.blinkStartMs;
      const unsigned long blinkDur = 170;
      if (elapsed >= blinkDur) {
        anim.blinking = false;
        anim.nextBlinkMs = nowMs + 2400 + (esp_random() % 3400);
      } else {
        float phase = (float)elapsed / (float)blinkDur;
        blinkScale = fabsf(1.0f - 2.0f * phase);
        if (blinkScale < 0.08f) blinkScale = 0.08f;
      }
    }
  }

  updateAltEyeMood(st, nowMs);

  bool inHelmet = (st.gearMask & GEAR_HELMET) != 0;
  float maxLook = inHelmet ? 10.0f : 16.0f;
  float clampedTargetX = anim.targetX;
  if (clampedTargetX > maxLook) clampedTargetX = maxLook;
  if (clampedTargetX < -maxLook) clampedTargetX = -maxLook;

  anim.lookX = lerpF(anim.lookX, clampedTargetX, 0.22f);
  anim.lookY = lerpF(anim.lookY, anim.targetY, 0.22f);
  anim.eyeW  = lerpF(anim.eyeW,  anim.targetW, 0.22f);
  anim.eyeH  = lerpF(anim.eyeH,  anim.targetH, 0.22f);

  const int centerX = W / 2 + (int)anim.lookX;
  const int eyeCenterY = (inHelmet ? HELMET_VISOR_CY : 92) + (int)(anim.lookY * 0.7f);
  int eyeSpacing = inHelmet ? 24 : 42;

  switch (st.profile) {
    case PROFILE_CAT:
      eyeSpacing = inHelmet ? 24 : 34;
      drawKawaiiCatFace(st, W, centerX, eyeCenterY, blinkScale, t, inHelmet);
      break;
    case PROFILE_BEAVER:
      eyeSpacing = inHelmet ? 23 : 32;
      drawBeaverFace(st, W, centerX, eyeCenterY, blinkScale, t, inHelmet);
      break;
    case PROFILE_SPONGEBOB:
      eyeSpacing = inHelmet ? 19 : 28;
      drawSpongeBobFace(st, W, centerX, eyeCenterY, blinkScale, t, inHelmet);
      break;
    case PROFILE_BMO:
      eyeSpacing = inHelmet ? 24 : 38;
      drawBmoFace(st, W, centerX, eyeCenterY, blinkScale, t, inHelmet);
      break;
    case PROFILE_JAKE:
      eyeSpacing = inHelmet ? 22 : 34;
      drawJakeFace(st, W, centerX, eyeCenterY, blinkScale, t, inHelmet);
      break;
    case PROFILE_CAPYBARA:
      eyeSpacing = inHelmet ? 24 : 38;
      drawCapybaraFace(st, W, centerX, eyeCenterY, blinkScale, t, inHelmet);
      break;
    case PROFILE_TARS:
    default: {
      if (inHelmet) {
        canvas.fillEllipse(140, HELMET_VISOR_CY, 56, 42, rgb565(8, 16, 28));
      }
      bool inShades = (st.gearMask & GEAR_SUNGLASSES) != 0;
      int ew = (int)(inHelmet ? (anim.eyeW * 0.62f) : anim.eyeW);
      int eh = (int)((inHelmet ? (anim.eyeH * 0.66f) : anim.eyeH) * blinkScale);
      if (inShades && !inHelmet) {
        if (ew > 42) ew = 42;
        if (eh > 36) eh = 36;
      }
      if (eh < 5) eh = 5;
      int rad = (eh < 24) ? (eh / 2) : (inHelmet ? 11 : 16);
      int leftX  = centerX - eyeSpacing - ew / 2;
      int rightX = centerX + eyeSpacing - ew / 2;
      int eyeY   = eyeCenterY - eh / 2;

      for (int i = 0; i < 2; i++) {
        int ex = (i == 0) ? leftX : rightX;
        int localH = eh;
        int localY = eyeY;
        if (st.state == FACE_THINKING && i == 1) {
          localH = (int)(eh * 0.86f);
          if (localH < 5) localH = 5;
          localY = eyeCenterY - localH / 2 + 2;
        }
        int localR = (localH < 24) ? (localH / 2) : rad;
        canvas.fillRoundRect(ex - 4, localY - 4, ew + 8, localH + 8, localR + 3, eyeGlow);
        canvas.fillRoundRect(ex, localY, ew, localH, localR, eyeMain);

        if (localH > 20) {
          int hiW = ew / 4;
          int hiH = localH / 4;
          if (hiW < 6) hiW = 6;
          if (hiH < 6) hiH = 6;
          canvas.fillRoundRect(ex + 6, localY + 6, hiW, hiH, hiW / 2, eyeHi);
        }
        if (st.state == FACE_SPEAKING && localH > 26 && !inHelmet) {
          canvas.fillEllipse(ex + ew / 2, localY + localH + 8, ew / 2 + 2, 13, bg);
        }
      }

      // When helmet is worn, omit mouth so eyes cleanly shine inside the clear visor!
      if (!inHelmet) {
        const int mouthY = 154;
        if (st.state == FACE_SPEAKING) {
          const int bars = 9;
          const int barW = 8;
          const int barGap = 5;
          const int totalW = bars * barW + (bars - 1) * barGap;
          const int startX = (W - totalW) / 2;
          for (int b = 0; b < bars; b++) {
            float centerWeight = 1.0f - fabsf((float)b - 4.0f) / 4.8f;
            float wave = 0.55f + 0.45f * sinf(t * 14.0f + b * 0.9f);
            int bh = 4 + (int)(24.0f * (0.15f + anim.smoothSpeak * 0.85f) * centerWeight * wave);
            if (bh > 24) bh = 24;
            canvas.fillRoundRect(startX + b * (barW + barGap), mouthY - bh / 2, barW, bh, 3, eyeMain);
          }
        } else if (st.state == FACE_THINKING) {
          for (int d = 0; d < 3; d++) {
            float pulse = 0.5f + 0.5f * sinf(t * 7.0f - d * 1.1f);
            int dr = 3 + (int)(pulse * 3.5f);
            canvas.fillCircle(W / 2 - 22 + d * 22, mouthY, dr, (pulse > 0.55f) ? eyeMain : eyeGlow);
          }
        } else if (st.state == FACE_LISTENING) {
          int lineW = 36 + (int)(anim.smoothMic * 84.0f);
          int lineH = 4 + (int)(anim.smoothMic * 6.0f);
          canvas.fillRoundRect((W - lineW) / 2, mouthY - lineH / 2, lineW, lineH, lineH / 2,
                               (anim.smoothMic > 0.14f) ? eyeMain : eyeGlow);
        } else {
          int barW = 90;
          int bx = (W - barW) / 2;
          canvas.fillRoundRect(bx, mouthY - 3, barW, 6, 3, rgb565(25, 35, 50));
          int pillX = bx + (int)((barW - 26) * (0.5f + 0.5f * sinf(t * 4.0f)));
          canvas.fillRoundRect(pillX, mouthY - 3, 26, 6, 3, eyeMain);
        }
      }
      break;
    }
  }

  if (st.gearMask & GEAR_SUNGLASSES) {
    int shadesY = eyeCenterY;
    if (!inHelmet && (st.profile == PROFILE_CAT || st.profile == PROFILE_BEAVER || st.profile == PROFILE_CAPYBARA)) {
      shadesY += 7; // Sit cleanly over lower-set animal eyes
    }
    drawWayfarerOverlay(centerX, shadesY, inHelmet, t);
  }
  if (inHelmet) {
    drawSpaceHelmetOverlay(W);
  }

  drawStatusBar(st, W, rgb565(12, 18, 30));
  drawWrappedCaption(st, W, H);
}

// =============================================================================
// SCREEN 2: TELEMETRY & SPEND-OVER-TIME INFO SCREEN
// =============================================================================
static void drawInfoScreen(const UiSharedState& st) {
  const int W = canvas.width();
  const int H = canvas.height();
  const uint16_t bg     = rgb565(7, 11, 20);
  const uint16_t cardBg = rgb565(14, 21, 34);
  const uint16_t gridC  = rgb565(28, 40, 58);
  const uint16_t sttCol = rgb565(0, 218, 255);   // Cyan = STT
  const uint16_t llmCol = rgb565(255, 190, 42);  // Gold = LLM
  const uint16_t ttsCol = rgb565(36, 245, 165);  // Mint = TTS

  canvas.fillScreen(bg);

  // Header bar: real NTP Date & Time + Wi-Fi bars (safely inset from rounded corners)
  char timeStr[28] = "TIME SYNCING...";
  struct tm ti;
  if (getLocalTime(&ti, 0)) {
    strftime(timeStr, sizeof(timeStr), "%b %d  %H:%M:%S", &ti);
  }
  canvas.setTextFont(2);
  canvas.setTextSize(1);
  canvas.setTextDatum(top_left);
  canvas.setTextColor(rgb565(225, 238, 252), bg);
  canvas.drawString("USAGE", 22, 7);

  canvas.setTextColor(rgb565(148, 178, 208), bg);
  canvas.setTextDatum(top_right);
  canvas.drawString(timeStr, W - 46, 7);
  drawWifiBars(W - 41, 8, anim.cachedRssi);

  // 3-Segment Pipeline Cards (y = 26..160): Large, high-legibility TextFont(2) readouts
  const UsageTelemetry& u = st.usage;

  char dgRemStr[16];
  if (u.dgBalanceKnown && u.dgBalanceUsd >= 0.0f) {
    snprintf(dgRemStr, sizeof(dgRemStr), "$%.2f", u.dgBalanceUsd);
  } else {
    snprintf(dgRemStr, sizeof(dgRemStr), "N/A");
  }

  char llmRemStr[20];
  if (u.llmReqRem >= 0) {
    snprintf(llmRemStr, sizeof(llmRemStr), "%dr/%.1fk", u.llmReqRem,
             (u.llmTokRem >= 0 ? u.llmTokRem : 0) / 1000.0f);
  } else if (u.llmTokRem >= 0) {
    snprintf(llmRemStr, sizeof(llmRemStr), "%.1fkTPM", u.llmTokRem / 1000.0f);
  } else {
    snprintf(llmRemStr, sizeof(llmRemStr), "--");
  }

  char leftTop[40], leftBot[40], rightBot[24];

  const int rX = 12;
  const int rW = W - 24;
  const int rH = 42;
  int y = 26;
  bool dgAlert = u.creditAlertActive && (strncmp(u.creditAlertBadge, "DG", 2) == 0 || strstr(u.creditAlertBadge, "DG") != nullptr);
  bool groqAlert = u.creditAlertActive && (strstr(u.creditAlertBadge, "GROQ") != nullptr);
  uint16_t alertBorder = rgb565(255, 70, 70);
  uint16_t valWhite    = rgb565(235, 245, 255);
  uint16_t subCol      = rgb565(175, 200, 224);

  canvas.setTextFont(2); // 16 px crisp proportional font for easy at-a-glance reading
  canvas.setTextSize(1);

  // Row 1: STT
  canvas.fillRoundRect(rX, y, rW, rH, 6, cardBg);
  if (dgAlert) canvas.drawRoundRect(rX, y, rW, rH, 6, alertBorder);
  canvas.fillRect(rX, y + 4, 4, rH - 8, dgAlert ? alertBorder : sttCol);
  snprintf(leftTop, sizeof(leftTop), "STT %s", u.sttModel);
  snprintf(leftBot, sizeof(leftBot), "%.0fs  $%.4f", u.sttAudioSec, u.sttSessionUsd);
  snprintf(rightBot, sizeof(rightBot), "%s", u.sttCostUnit);
  canvas.setTextDatum(top_left);
  canvas.setTextColor(dgAlert ? alertBorder : sttCol, cardBg);
  canvas.drawString(leftTop, rX + 8, y + 3);
  canvas.setTextColor(subCol, cardBg);
  canvas.drawString(leftBot, rX + 8, y + 22);
  canvas.setTextDatum(top_right);
  canvas.setTextColor(dgAlert ? alertBorder : valWhite, cardBg);
  canvas.drawString(dgRemStr, rX + rW - 6, y + 3);
  canvas.setTextColor(rgb565(125, 154, 182), cardBg);
  canvas.drawString(rightBot, rX + rW - 6, y + 22);

  // Row 2: LLM
  y += rH + 4;
  canvas.fillRoundRect(rX, y, rW, rH, 6, cardBg);
  if (groqAlert) canvas.drawRoundRect(rX, y, rW, rH, 6, alertBorder);
  canvas.fillRect(rX, y + 4, 4, rH - 8, groqAlert ? alertBorder : llmCol);
  snprintf(leftTop, sizeof(leftTop), "LLM %s", u.llmModel);
  snprintf(leftBot, sizeof(leftBot), "%ut  $%.4f", (unsigned int)u.llmSessionTok, u.llmSessionUsd);
  snprintf(rightBot, sizeof(rightBot), "%.0ft/m", u.llmTokPerMin);
  canvas.setTextDatum(top_left);
  canvas.setTextColor(groqAlert ? alertBorder : llmCol, cardBg);
  canvas.drawString(leftTop, rX + 8, y + 3);
  canvas.setTextColor(subCol, cardBg);
  canvas.drawString(leftBot, rX + 8, y + 22);
  canvas.setTextDatum(top_right);
  canvas.setTextColor(groqAlert ? alertBorder : valWhite, cardBg);
  canvas.drawString(llmRemStr, rX + rW - 6, y + 3);
  canvas.setTextColor(rgb565(125, 154, 182), cardBg);
  canvas.drawString(rightBot, rX + rW - 6, y + 22);

  // Row 3: TTS
  y += rH + 4;
  canvas.fillRoundRect(rX, y, rW, rH, 6, cardBg);
  if (dgAlert) canvas.drawRoundRect(rX, y, rW, rH, 6, alertBorder);
  canvas.fillRect(rX, y + 4, 4, rH - 8, dgAlert ? alertBorder : ttsCol);
  snprintf(leftTop, sizeof(leftTop), "TTS %s", u.ttsModel);
  snprintf(leftBot, sizeof(leftBot), "%uc  $%.4f", (unsigned int)u.ttsSessionChars, u.ttsSessionUsd);
  snprintf(rightBot, sizeof(rightBot), "%s", u.ttsCostUnit);
  canvas.setTextDatum(top_left);
  canvas.setTextColor(dgAlert ? alertBorder : ttsCol, cardBg);
  canvas.drawString(leftTop, rX + 8, y + 3);
  canvas.setTextColor(subCol, cardBg);
  canvas.drawString(leftBot, rX + 8, y + 22);
  canvas.setTextDatum(top_right);
  canvas.setTextColor(dgAlert ? alertBorder : valWhite, cardBg);
  canvas.drawString(dgRemStr, rX + rW - 6, y + 3);
  canvas.setTextColor(rgb565(125, 154, 182), cardBg);
  canvas.drawString(rightBot, rX + rW - 6, y + 22);

  // Lower Panel: Compact Stacked Spend-Over-Time Bar Chart (y = 165..229)
  const int pX = 14;
  const int pY = 165;
  const int pW = W - 28;
  const int pH = H - pY - 11;
  canvas.fillRoundRect(pX, pY, pW, pH, 8, cardBg);
  canvas.drawRoundRect(pX, pY, pW, pH, 8, gridC);

  canvas.setTextFont(1);
  canvas.setTextSize(1);
  canvas.setTextDatum(top_left);

  float totalSessUsd = u.sttSessionUsd + u.llmSessionUsd + u.ttsSessionUsd;
  char titleBuf[36];
  snprintf(titleBuf, sizeof(titleBuf), "24m SPEND  Tot:$%.4f", totalSessUsd);
  canvas.setTextColor(rgb565(205, 224, 242), cardBg);
  canvas.drawString(titleBuf, pX + 7, pY + 4);

  // Compact inline legend on the right side of the chart header
  const int legY = pY + 5;
  canvas.fillRect(pX + pW - 86, legY, 5, 5, sttCol);
  canvas.setTextColor(sttCol, cardBg); canvas.drawString("STT", pX + pW - 79, legY - 1);
  canvas.fillRect(pX + pW - 56, legY, 5, 5, llmCol);
  canvas.setTextColor(llmCol, cardBg); canvas.drawString("LLM", pX + pW - 49, legY - 1);
  canvas.fillRect(pX + pW - 26, legY, 5, 5, ttsCol);
  canvas.setTextColor(ttsCol, cardBg); canvas.drawString("TTS", pX + pW - 19, legY - 1);

  // Plot area inside compact card
  const int gX = pX + 34;
  const int gY = pY + 16;
  const int gW = pW - 42;
  const int gH = pH - 29;

  // Find peak bucket total (in micro-dollars; minimum scale 100 micro-USD = 0.01 cents)
  float maxBucket = 100.0f;
  for (int i = 0; i < USAGE_HIST_BUCKETS; i++) {
    float tot = u.histSttMicroUsd[i] + u.histLlmMicroUsd[i] + u.histTtsMicroUsd[i];
    if (tot > maxBucket) maxBucket = tot;
  }

  // Horizontal grid lines + Y-axis labels (cents / millicents)
  for (int g = 0; g <= 2; g++) {
    int ly = gY + (g * gH) / 2;
    canvas.drawLine(gX, ly, gX + gW, ly, gridC);
  }
  char yTopLbl[12];
  if (maxBucket >= 10000.0f) {
    snprintf(yTopLbl, sizeof(yTopLbl), "%.1fc", maxBucket / 10000.0f);
  } else {
    snprintf(yTopLbl, sizeof(yTopLbl), "%.2fc", maxBucket / 10000.0f);
  }
  canvas.setTextColor(rgb565(118, 142, 168), cardBg);
  canvas.drawString(yTopLbl, pX + 4, gY - 2);
  canvas.drawString("0",     pX + 22, gY + gH - 6);

  // Draw 24 stacked bars (oldest left -> newest right)
  const int barSlot = gW / USAGE_HIST_BUCKETS;
  const int barW = (barSlot > 3) ? (barSlot - 2) : 2;
  for (int i = 0; i < USAGE_HIST_BUCKETS; i++) {
    int bx = gX + i * barSlot + 1;
    int baseY = gY + gH;

    int hStt = (int)((u.histSttMicroUsd[i] / maxBucket) * (float)gH);
    int hLlm = (int)((u.histLlmMicroUsd[i] / maxBucket) * (float)gH);
    int hTts = (int)((u.histTtsMicroUsd[i] / maxBucket) * (float)gH);
    if (u.histSttMicroUsd[i] > 0.5f && hStt == 0) hStt = 1;
    if (u.histLlmMicroUsd[i] > 0.5f && hLlm == 0) hLlm = 1;
    if (u.histTtsMicroUsd[i] > 0.5f && hTts == 0) hTts = 1;

    int curY = baseY;
    if (hStt > 0) {
      int dh = (curY - hStt < gY) ? (curY - gY) : hStt;
      if (dh > 0) { canvas.fillRect(bx, curY - dh, barW, dh, sttCol); curY -= dh; }
    }
    if (hLlm > 0) {
      int dh = (curY - hLlm < gY) ? (curY - gY) : hLlm;
      if (dh > 0) { canvas.fillRect(bx, curY - dh, barW, dh, llmCol); curY -= dh; }
    }
    if (hTts > 0) {
      int dh = (curY - hTts < gY) ? (curY - gY) : hTts;
      if (dh > 0) { canvas.fillRect(bx, curY - dh, barW, dh, ttsCol); curY -= dh; }
    }
  }

  // X-axis time labels
  canvas.setTextColor(rgb565(120, 144, 170), cardBg);
  canvas.drawString("-24m", gX, gY + gH + 4);
  canvas.drawString("-12m", gX + gW / 2 - 12, gY + gH + 4);
  canvas.drawString("Now",  gX + gW - 18, gY + gH + 4);
}

// =============================================================================
// SCREEN 3: SLEEP MODE & CYCLING SCREENSAVERS (HYPERSPACE, PONG, INVADERS, GEOM)
// =============================================================================
static void drawSleepChrome(int W, int H, const char* modeLabel);

struct Star3D {
  float x, y, z;
  float prevZ;
  uint8_t tint; // 0=pure white, 1=ice cyan, 2=warm gold
};
static const int NUM_STARS = 90;
static Star3D stars[NUM_STARS];
static bool starsInit = false;

static void respawnStar(Star3D& s, bool randomZ) {
  // Spread across normalized [-1.0, 1.0] avoiding dead-center zero
  float rx = ((float)(esp_random() % 2001) - 1000.0f) / 1000.0f;
  float ry = ((float)(esp_random() % 2001) - 1000.0f) / 1000.0f;
  if (fabsf(rx) < 0.04f && fabsf(ry) < 0.04f) rx = (rx >= 0) ? 0.12f : -0.12f;
  s.x = rx;
  s.y = ry;
  s.z = randomZ ? (0.08f + ((float)(esp_random() % 920) / 1000.0f)) : 1.0f;
  s.prevZ = s.z;
  s.tint = (uint8_t)(esp_random() % 6);
}

// Screensaver 0: "Jump to Lightspeed" 3D Hyperspace Starfield!
static void drawSaverStarfield(int W, int H, float t) {
  const uint16_t bg = rgb565(3, 5, 12);
  canvas.fillScreen(bg);

  if (!starsInit) {
    for (int i = 0; i < NUM_STARS; i++) respawnStar(stars[i], true);
    starsInit = true;
  }

  // Smooth 11-second cycle: calm star cruise -> dramatic hyperspace jump -> settle back
  float cyc = fmodf(t, 11.0f);
  float warp = 0.0f;
  if (cyc >= 3.0f && cyc < 4.5f) {
    // Smooth acceleration into lightspeed
    float u = (cyc - 3.0f) / 1.5f;
    warp = u * u * (3.0f - 2.0f * u);
  } else if (cyc >= 4.5f && cyc < 9.0f) {
    // Full hyperspace streaks!
    warp = 1.0f;
  } else if (cyc >= 9.0f && cyc < 10.5f) {
    // Smooth drop back to sublight
    float u = 1.0f - (cyc - 9.0f) / 1.5f;
    warp = u * u * (3.0f - 2.0f * u);
  }

  const float speed = 0.012f + warp * 0.068f;
  const float streakMul = 1.0f + warp * 5.2f;
  const float cx = W * 0.5f;
  const float cy = H * 0.5f;
  const float fov = 135.0f;

  // Subtle hyperspace blue tunnel glow when at lightspeed
  if (warp > 0.25f) {
    uint8_t glowB = (uint8_t)(warp * 42.0f);
    uint8_t glowG = (uint8_t)(warp * 24.0f);
    canvas.drawCircle((int)cx, (int)cy, 28 + (int)(warp * 18), rgb565(glowG / 2, glowG, glowB));
  }

  for (int i = 0; i < NUM_STARS; i++) {
    Star3D& s = stars[i];
    s.prevZ = s.z;
    s.z -= speed;
    if (s.z <= 0.03f) {
      respawnStar(s, false);
      continue;
    }

    float tailZ = s.z + speed * streakMul;
    if (tailZ > 1.0f) tailZ = 1.0f;

    int x1 = (int)(cx + (s.x / s.z) * fov);
    int y1 = (int)(cy + (s.y / s.z) * fov);
    int x0 = (int)(cx + (s.x / tailZ) * fov);
    int y0 = (int)(cy + (s.y / tailZ) * fov);

    if (x1 < -10 || x1 > W + 10 || y1 < -10 || y1 > H + 10) {
      respawnStar(s, false);
      continue;
    }

    // Brightness ramps smoothly as star approaches viewer
    float depth = 1.0f - s.z;
    if (depth < 0.0f) depth = 0.0f;
    int br = 80 + (int)(depth * 175.0f);
    if (br > 255) br = 255;

    uint16_t streakCol;
    uint16_t headCol;
    if (warp > 0.35f) {
      // Iconic Millennium Falcon electric ice-blue streaks + white tips
      streakCol = rgb565((uint8_t)(br * 0.45f), (uint8_t)(br * 0.82f), (uint8_t)br);
      headCol   = rgb565((uint8_t)br, (uint8_t)br, 255);
    } else if (s.tint == 1 || s.tint == 2) {
      streakCol = rgb565((uint8_t)(br * 0.65f), (uint8_t)(br * 0.88f), (uint8_t)br);
      headCol   = streakCol;
    } else if (s.tint == 3) {
      streakCol = rgb565((uint8_t)br, (uint8_t)(br * 0.92f), (uint8_t)(br * 0.72f));
      headCol   = streakCol;
    } else {
      streakCol = rgb565((uint8_t)br, (uint8_t)br, (uint8_t)br);
      headCol   = streakCol;
    }

    if (warp > 0.15f) {
      canvas.drawLine(x0, y0, x1, y1, streakCol);
      if (depth > 0.55f) {
        canvas.drawLine(x0 + 1, y0, x1 + 1, y1, streakCol);
      }
      canvas.fillCircle(x1, y1, (depth > 0.65f) ? 2 : 1, headCol);
    } else {
      int r = (depth > 0.72f) ? 2 : 1;
      canvas.fillCircle(x1, y1, r, headCol);
    }
  }

  drawSleepChrome(W, H, (warp > 0.5f) ? "LIGHTSPEED" : "STARFIELD");
}

struct PongState {
  bool init = false;
  float bx = 140.0f, by = 122.0f;
  float vx = 3.2f,   vy = 2.1f;
  float p1y = 122.0f, p2y = 122.0f;
  float trailX[5] = {140, 140, 140, 140, 140};
  float trailY[5] = {122, 122, 122, 122, 122};
  int score1 = 0, score2 = 0;
};
static PongState pong;

struct InvaderState {
  bool init = false;
  uint8_t alive[3][7];
  float fleetX = 48.0f;
  float fleetY = 48.0f;
  float fleetDir = 1.0f;
  float shipX = 140.0f;
  bool bulletActive = false;
  float bulletX = 140.0f, bulletY = 190.0f;
  int explTimer = 0;
  int explX = 0, explY = 0;
  int score = 0;
  unsigned long lastStepMs = 0;
  bool animFrame = false;
};
static InvaderState inv;

struct GeomShape {
  float x, y, vx, vy;
  float angle, vAngle;
  float radius;
  int sides; // 0 = ring, 3 = tri, 4 = diamond, 5 = pent, 6 = hex
  uint16_t color;
};
static GeomShape geomShapes[6];
static bool geomInit = false;

static void drawSleepChrome(int W, int H, const char* modeLabel) {
  // 2x bigger "TARS IS DREAMING..." header + NTP clock, safely inset from rounded corners
  char clk[16] = "";
  struct tm ti;
  if (getLocalTime(&ti, 0)) {
    strftime(clk, sizeof(clk), "%H:%M", &ti);
  }
  canvas.setTextFont(2);
  canvas.setTextSize(1);
  canvas.setTextDatum(top_left);
  canvas.setTextColor(rgb565(175, 224, 255), rgb565(5, 8, 15));
  canvas.drawString("TARS IS DREAMING...", 22, 6);

  if (clk[0]) {
    canvas.setTextFont(2);
    canvas.setTextDatum(top_right);
    canvas.setTextColor(rgb565(132, 168, 202), rgb565(5, 8, 15));
    canvas.drawString(clk, W - 22, 6);
  }

  char foot[48];
  snprintf(foot, sizeof(foot), "%s | Speak/Clap/B", modeLabel);
  canvas.setTextFont(1);
  canvas.setTextDatum(bottom_center);
  canvas.setTextColor(rgb565(82, 108, 138), rgb565(5, 8, 15));
  canvas.drawString(foot, W / 2, H - 8);
}

// Screensaver 1: Auto-Pong — glowing retro neon AI rally
static void drawSaverPong(int W, int H) {
  const uint16_t bg = rgb565(5, 8, 15);
  canvas.fillScreen(bg);

  const int topY = 26;
  const int botY = H - 22;
  const int leftX = 20;
  const int rightX = W - 20;
  const int padH = 34;

  if (!pong.init) {
    pong.bx = W / 2.0f; pong.by = (topY + botY) / 2.0f;
    pong.vx = 3.4f; pong.vy = 2.2f;
    pong.p1y = pong.by; pong.p2y = pong.by;
    pong.score1 = pong.score2 = 0;
    pong.init = true;
  }

  // Update ball trail & position
  for (int i = 4; i > 0; i--) {
    pong.trailX[i] = pong.trailX[i - 1];
    pong.trailY[i] = pong.trailY[i - 1];
  }
  pong.trailX[0] = pong.bx;
  pong.trailY[0] = pong.by;

  pong.bx += pong.vx;
  pong.by += pong.vy;
  if (pong.by < topY + 5) { pong.by = topY + 5; pong.vy = fabsf(pong.vy); }
  if (pong.by > botY - 5) { pong.by = botY - 5; pong.vy = -fabsf(pong.vy); }

  // AI paddles track smoothly (with tiny speed cap so rallies occasionally score!)
  float target1 = (pong.vx < 0) ? pong.by : ((topY + botY) * 0.5f);
  float target2 = (pong.vx > 0) ? pong.by : ((topY + botY) * 0.5f);
  float maxSpd = 2.85f;
  float d1 = target1 - pong.p1y;
  if (d1 > maxSpd) d1 = maxSpd; else if (d1 < -maxSpd) d1 = -maxSpd;
  pong.p1y += d1;
  float d2 = target2 - pong.p2y;
  if (d2 > maxSpd) d2 = maxSpd; else if (d2 < -maxSpd) d2 = -maxSpd;
  pong.p2y += d2;

  float minP = topY + padH / 2.0f + 2;
  float maxP = botY - padH / 2.0f - 2;
  if (pong.p1y < minP) pong.p1y = minP; else if (pong.p1y > maxP) pong.p1y = maxP;
  if (pong.p2y < minP) pong.p2y = minP; else if (pong.p2y > maxP) pong.p2y = maxP;

  // Paddle collisions
  if (pong.vx < 0 && pong.bx <= leftX + 10 && pong.bx >= leftX) {
    if (fabsf(pong.by - pong.p1y) <= padH / 2.0f + 5.0f) {
      pong.vx = fabsf(pong.vx);
      pong.vy = (pong.by - pong.p1y) * 0.14f + (((int)(esp_random() % 7) - 3) * 0.18f);
    }
  }
  if (pong.vx > 0 && pong.bx >= rightX - 10 && pong.bx <= rightX) {
    if (fabsf(pong.by - pong.p2y) <= padH / 2.0f + 5.0f) {
      pong.vx = -fabsf(pong.vx);
      pong.vy = (pong.by - pong.p2y) * 0.14f + (((int)(esp_random() % 7) - 3) * 0.18f);
    }
  }

  // Scoring
  if (pong.bx < leftX - 8) {
    pong.score2 = (pong.score2 + 1) % 100;
    pong.bx = W / 2.0f; pong.by = (topY + botY) / 2.0f;
    pong.vx = 3.3f; pong.vy = ((esp_random() & 1) ? 2.1f : -2.1f);
  } else if (pong.bx > rightX + 8) {
    pong.score1 = (pong.score1 + 1) % 100;
    pong.bx = W / 2.0f; pong.by = (topY + botY) / 2.0f;
    pong.vx = -3.3f; pong.vy = ((esp_random() & 1) ? 2.1f : -2.1f);
  }

  // Draw arena & dashed midline
  canvas.drawRoundRect(leftX - 4, topY, (rightX - leftX) + 8, botY - topY, 6, rgb565(26, 42, 62));
  for (int y = topY + 6; y < botY - 6; y += 10) {
    canvas.fillRect(W / 2 - 1, y, 2, 5, rgb565(34, 54, 78));
  }

  // Scores
  char s1[8], s2[8];
  snprintf(s1, sizeof(s1), "%02d", pong.score1);
  snprintf(s2, sizeof(s2), "%02d", pong.score2);
  canvas.setTextFont(2);
  canvas.setTextDatum(top_right);
  canvas.setTextColor(rgb565(40, 215, 255), bg);
  canvas.drawString(s1, W / 2 - 14, topY + 6);
  canvas.setTextDatum(top_left);
  canvas.setTextColor(rgb565(45, 245, 165), bg);
  canvas.drawString(s2, W / 2 + 14, topY + 6);

  // Paddles
  canvas.fillRoundRect(leftX,      (int)pong.p1y - padH / 2, 6, padH, 3, rgb565(0, 225, 255));
  canvas.fillRoundRect(rightX - 6, (int)pong.p2y - padH / 2, 6, padH, 3, rgb565(36, 248, 170));

  // Ball motion trail + ball
  for (int i = 4; i >= 1; i--) {
    uint8_t br = (uint8_t)(200 - i * 38);
    canvas.fillCircle((int)pong.trailX[i], (int)pong.trailY[i], 4 - i / 2, rgb565(br, br, br / 2));
  }
  canvas.fillCircle((int)pong.bx, (int)pong.by, 4, rgb565(255, 240, 120));

  drawSleepChrome(W, H, "AUTO-PONG");
}

// Screensaver 2: Auto-Space Invaders — pixel alien formation + autonomous defender!
static void resetInvaderWave() {
  for (int r = 0; r < 3; r++) {
    for (int c = 0; c < 7; c++) inv.alive[r][c] = 1;
  }
  inv.fleetX = 40.0f;
  inv.fleetY = 44.0f;
  inv.fleetDir = 1.0f;
  inv.init = true;
}

static void drawAlienSprite(int x, int y, int row, bool frame, uint16_t col) {
  // Crisp 8x6 retro pixel alien scaled 2x -> 16x12 px
  static const uint8_t sprA[3][6] = {
    {0x18, 0x3C, 0x7E, 0xDB, 0xFF, 0x24}, // Squid
    {0x42, 0x24, 0x7E, 0xDB, 0xFF, 0x81}, // Crab
    {0x3C, 0x7E, 0xDB, 0xFF, 0x5A, 0x81}  // Octopus
  };
  static const uint8_t sprB[3][6] = {
    {0x18, 0x3C, 0x7E, 0xDB, 0xFF, 0x42},
    {0x42, 0xA5, 0xFF, 0xDB, 0x7E, 0x24},
    {0x3C, 0x7E, 0xDB, 0xFF, 0x24, 0x5A}
  };
  const uint8_t* bits = frame ? sprB[row % 3] : sprA[row % 3];
  for (int r = 0; r < 6; r++) {
    uint8_t m = bits[r];
    for (int c = 0; c < 8; c++) {
      if (m & (0x80 >> c)) {
        canvas.fillRect(x + c * 2, y + r * 2, 2, 2, col);
      }
    }
  }
}

static void drawSaverInvaders(int W, int H, unsigned long nowMs) {
  const uint16_t bg = rgb565(5, 8, 15);
  canvas.fillScreen(bg);
  if (!inv.init) resetInvaderWave();

  // Step alien formation every 360 ms
  int aliveCount = 0;
  float targetColX = W / 2.0f;
  bool foundTarget = false;
  float minX = 999, maxX = -999;

  for (int r = 2; r >= 0; r--) {
    for (int c = 0; c < 7; c++) {
      if (!inv.alive[r][c]) continue;
      aliveCount++;
      float ax = inv.fleetX + c * 26.0f;
      if (ax < minX) minX = ax;
      if (ax + 16 > maxX) maxX = ax + 16;
      if (!foundTarget) {
        targetColX = ax + 8.0f;
        foundTarget = true;
      }
    }
  }

  if (aliveCount == 0) {
    resetInvaderWave();
    return;
  }

  if (nowMs - inv.lastStepMs >= 320) {
    inv.lastStepMs = nowMs;
    inv.animFrame = !inv.animFrame;
    inv.fleetX += inv.fleetDir * 6.0f;
    if (maxX >= W - 26 && inv.fleetDir > 0) {
      inv.fleetDir = -1.0f;
      inv.fleetY += 7.0f;
    } else if (minX <= 26 && inv.fleetDir < 0) {
      inv.fleetDir = 1.0f;
      inv.fleetY += 7.0f;
    }
    if (inv.fleetY > 118.0f) {
      resetInvaderWave();
    }
  }

  // Autonomous defender moves toward lowest surviving invader & fires!
  float dx = targetColX - inv.shipX;
  if (dx > 3.2f) dx = 3.2f; else if (dx < -3.2f) dx = -3.2f;
  inv.shipX += dx;
  if (!inv.bulletActive && fabsf(targetColX - inv.shipX) < 10.0f) {
    inv.bulletActive = true;
    inv.bulletX = inv.shipX;
    inv.bulletY = H - 38.0f;
  }

  // Advance laser & test hit
  if (inv.bulletActive) {
    inv.bulletY -= 6.5f;
    if (inv.bulletY < 28.0f) {
      inv.bulletActive = false;
    } else {
      for (int r = 2; r >= 0 && inv.bulletActive; r--) {
        for (int c = 0; c < 7 && inv.bulletActive; c++) {
          if (!inv.alive[r][c]) continue;
          float ax = inv.fleetX + c * 26.0f;
          float ay = inv.fleetY + r * 20.0f;
          if (inv.bulletX >= ax - 2 && inv.bulletX <= ax + 18 &&
              inv.bulletY >= ay && inv.bulletY <= ay + 14) {
            inv.alive[r][c] = 0;
            inv.bulletActive = false;
            inv.explTimer = 7;
            inv.explX = (int)(ax + 8);
            inv.explY = (int)(ay + 6);
            inv.score += (3 - r) * 10;
          }
        }
      }
    }
  }

  // Draw invaders
  uint16_t rowCols[3] = {rgb565(255, 85, 200), rgb565(0, 225, 255), rgb565(90, 250, 120)};
  for (int r = 0; r < 3; r++) {
    for (int c = 0; c < 7; c++) {
      if (inv.alive[r][c]) {
        drawAlienSprite((int)(inv.fleetX + c * 26.0f), (int)(inv.fleetY + r * 20.0f),
                        r, inv.animFrame, rowCols[r]);
      }
    }
  }

  // Pixel shields
  uint16_t shieldCol = rgb565(36, 175, 95);
  for (int s = 0; s < 3; s++) {
    int sx = 54 + s * 76;
    canvas.fillRoundRect(sx, H - 56, 22, 9, 3, shieldCol);
    canvas.fillRect(sx + 6, H - 50, 10, 4, bg);
  }

  // Explosion spark
  if (inv.explTimer > 0) {
    int r = (8 - inv.explTimer) * 2;
    uint16_t ec = rgb565(255, 210, 65);
    canvas.drawLine(inv.explX - r, inv.explY - r, inv.explX + r, inv.explY + r, ec);
    canvas.drawLine(inv.explX + r, inv.explY - r, inv.explX - r, inv.explY + r, ec);
    canvas.drawLine(inv.explX - r, inv.explY, inv.explX + r, inv.explY, rgb565(255, 110, 60));
    inv.explTimer--;
  }

  // Laser bolt
  if (inv.bulletActive) {
    canvas.fillRect((int)inv.bulletX - 1, (int)inv.bulletY, 3, 9, rgb565(255, 235, 90));
  }

  // Defender cannon
  int sx = (int)inv.shipX;
  int sy = H - 36;
  canvas.fillRoundRect(sx - 11, sy, 22, 8, 2, rgb565(0, 230, 255));
  canvas.fillRect(sx - 3, sy - 5, 6, 5, rgb565(180, 250, 255));

  // Score label
  char sc[20];
  snprintf(sc, sizeof(sc), "SCORE %04d", inv.score % 10000);
  canvas.setTextFont(1);
  canvas.setTextDatum(top_center);
  canvas.setTextColor(rgb565(175, 210, 240), bg);
  canvas.drawString(sc, W / 2, 24);

  drawSleepChrome(W, H, "INVADERS");
}

// Screensaver 3: Floating Geometric Shapes — calm rotating glowing polygons
static void drawSaverGeometry(int W, int H, float t) {
  const uint16_t bg = rgb565(5, 8, 16);
  canvas.fillScreen(bg);

  if (!geomInit) {
    uint16_t cols[6] = {
      rgb565(0, 225, 255), rgb565(255, 190, 50), rgb565(40, 245, 170),
      rgb565(195, 110, 255), rgb565(255, 105, 155), rgb565(90, 185, 255)
    };
    int sides[6] = {3, 6, 4, 0, 5, 3};
    for (int i = 0; i < 6; i++) {
      geomShapes[i].x = 55.0f + i * 32.0f;
      geomShapes[i].y = 55.0f + (i % 3) * 52.0f;
      geomShapes[i].vx = ((i & 1) ? 1.15f : -1.05f) * (0.75f + (i % 3) * 0.25f);
      geomShapes[i].vy = ((i % 3 == 0) ? 1.0f : -0.95f) * (0.7f + (i & 1) * 0.35f);
      geomShapes[i].angle = i * 0.8f;
      geomShapes[i].vAngle = ((i & 1) ? 0.025f : -0.022f);
      geomShapes[i].radius = 16.0f + (i % 3) * 8.0f;
      geomShapes[i].sides = sides[i];
      geomShapes[i].color = cols[i];
    }
    geomInit = true;
  }

  for (int i = 0; i < 6; i++) {
    GeomShape& s = geomShapes[i];
    s.x += s.vx;
    s.y += s.vy;
    s.angle += s.vAngle;

    float minX = 24.0f + s.radius;
    float maxX = W - 24.0f - s.radius;
    float minY = 28.0f + s.radius;
    float maxY = H - 26.0f - s.radius;
    if (s.x < minX) { s.x = minX; s.vx = fabsf(s.vx); }
    if (s.x > maxX) { s.x = maxX; s.vx = -fabsf(s.vx); }
    if (s.y < minY) { s.y = minY; s.vy = fabsf(s.vy); }
    if (s.y > maxY) { s.y = maxY; s.vy = -fabsf(s.vy); }

    if (s.sides == 0) {
      int pr = (int)(s.radius * (0.85f + 0.15f * sinf(t * 2.5f + i)));
      canvas.drawCircle((int)s.x, (int)s.y, pr, s.color);
      canvas.drawCircle((int)s.x, (int)s.y, pr - 1, s.color);
      canvas.drawCircle((int)s.x, (int)s.y, pr / 2, rgb565(65, 95, 130));
    } else {
      float step = 2.0f * 3.14159265f / (float)s.sides;
      int px[8], py[8];
      for (int k = 0; k < s.sides; k++) {
        float a = s.angle + k * step;
        px[k] = (int)(s.x + cosf(a) * s.radius);
        py[k] = (int)(s.y + sinf(a) * s.radius);
      }
      for (int k = 0; k < s.sides; k++) {
        int nk = (k + 1) % s.sides;
        canvas.drawLine(px[k], py[k], px[nk], py[nk], s.color);
        canvas.drawLine(px[k] + 1, py[k], px[nk] + 1, py[nk], s.color);
      }
      // Inner counter-rotating wireframe accent
      float innerR = s.radius * 0.48f;
      for (int k = 0; k < s.sides; k++) {
        float a1 = -s.angle * 1.4f + k * step;
        float a2 = -s.angle * 1.4f + ((k + 1) % s.sides) * step;
        canvas.drawLine((int)(s.x + cosf(a1) * innerR), (int)(s.y + sinf(a1) * innerR),
                        (int)(s.x + cosf(a2) * innerR), (int)(s.y + sinf(a2) * innerR),
                        rgb565(75, 102, 135));
      }
    }
  }

  drawSleepChrome(W, H, "GEOMETRY");
}

// =============================================================================
// Screensaver 4: Penrose P2 Kites & Darts Tiling (Random Bloom Origin Each Cycle!)
// =============================================================================
struct PenTri {
  uint8_t type; // 0 = Half-Kite (36-72-72, hidden axis AC), 1 = Half-Dart (108-36-36, hidden axis AC)
  float ax, ay, bx, by, cx, cy;
};
static PenTri* penTris = nullptr;
static int penTriCount = 0;
static float penOriginX = 140.0f;
static float penOriginY = 120.0f;
static float penBaseRot = 0.0f;
static unsigned long penCycleStartMs = 0;

static void buildPenroseKitesAndDarts() {
  if (penTris != nullptr) return;
  const int MAX_TRIS = 700;
  PenTri* bufA = (PenTri*)ps_malloc(MAX_TRIS * sizeof(PenTri));
  PenTri* bufB = (PenTri*)ps_malloc(MAX_TRIS * sizeof(PenTri));
  if (!bufA || !bufB) {
    if (bufA) free(bufA);
    if (bufB) free(bufB);
    return;
  }

  // Start with a 10-triangle decagonal Sun of 5 complete Kites (shared hidden axis AC)
  int countA = 0;
  for (int i = 0; i < 10; i++) {
    float a0 = (2 * i)     * 3.14159265f / 10.0f;
    float a1 = (2 * i + 2) * 3.14159265f / 10.0f;
    float x0 = cosf(a0), y0 = sinf(a0);
    float x1 = cosf(a1), y1 = sinf(a1);
    if ((i & 1) == 0) {
      // Even: B=a0 (outer seam), C=a1 (shared kite symmetry axis with odd neighbor!)
      bufA[countA++] = {0, 0.0f, 0.0f, x0, y0, x1, y1};
    } else {
      // Odd: C=a0 (shared kite symmetry axis with even neighbor!), B=a1 (outer seam)
      bufA[countA++] = {0, 0.0f, 0.0f, x1, y1, x0, y0};
    }
  }

  const float invPhi = 0.61803398875f; // 1 / phi
  // 4 levels of P2 Kites & Darts subdivision -> 540 triangles (270 complete Kites & Darts!)
  for (int iter = 0; iter < 4; iter++) {
    int countB = 0;
    for (int i = 0; i < countA; i++) {
      const PenTri& tr = bufA[i];
      if (tr.type == 0) {
        // Half-Kite (A=36, B=72 outer, C=72 axis) -> 2 Half-Kites + 1 Half-Dart
        if (countB + 3 > MAX_TRIS) break;
        float qx = tr.ax + (tr.bx - tr.ax) * invPhi;
        float qy = tr.ay + (tr.by - tr.ay) * invPhi;
        float rx = tr.cx + (tr.ax - tr.cx) * invPhi;
        float ry = tr.cy + (tr.ay - tr.cy) * invPhi;
        bufB[countB++] = {0, tr.cx, tr.cy, tr.bx, tr.by, qx, qy}; // Half-Kite (axis CQ)
        bufB[countB++] = {0, tr.cx, tr.cy, rx, ry, qx, qy};       // Half-Kite (axis CQ)
        bufB[countB++] = {1, rx, ry, qx, qy, tr.ax, tr.ay};       // Half-Dart (axis RA)
      } else {
        // Half-Dart (A=108 notch, B=36 wing, C=36 axis tip) -> 1 Half-Kite + 1 Half-Dart
        if (countB + 2 > MAX_TRIS) break;
        float px = tr.cx + (tr.bx - tr.cx) * invPhi;
        float py = tr.cy + (tr.by - tr.cy) * invPhi;
        bufB[countB++] = {0, tr.cx, tr.cy, px, py, tr.ax, tr.ay}; // Half-Kite (axis CA)
        bufB[countB++] = {1, px, py, tr.ax, tr.ay, tr.bx, tr.by}; // Half-Dart (axis PB)
      }
    }
    PenTri* tmp = bufA; bufA = bufB; bufB = tmp;
    countA = countB;
  }

  free(bufB);
  penTris = bufA;
  penTriCount = countA;
}

static void pickRandomPenroseOrigin(int W, int H, unsigned long nowMs) {
  penOriginX = 44.0f + (float)(esp_random() % (W - 88));
  penOriginY = 42.0f + (float)(esp_random() % (H - 84));
  penBaseRot = ((float)(esp_random() % 628)) / 100.0f;
  penCycleStartMs = nowMs;
}

static void drawSaverPenrose(int W, int H, float t) {
  const uint16_t bg = rgb565(6, 10, 18);
  canvas.fillScreen(bg);
  buildPenroseKitesAndDarts();
  if (!penTris || penTriCount == 0) {
    drawSleepChrome(W, H, "KITES & DARTS");
    return;
  }

  unsigned long nowMs = millis();
  // Start a fresh random-origin bloom every ~10 seconds (and on first entry)
  if (penCycleStartMs == 0 || (nowMs - penCycleStartMs) >= 10000UL) {
    pickRandomPenroseOrigin(W, H, nowMs);
  }

  float cycSec = (float)(nowMs - penCycleStartMs) * 0.001f;
  // Smooth radial bloom from random spot outward across the entire screen
  float maxRad = (cycSec < 7.5f) ? ((cycSec / 7.5f) * 1.15f) : 1.15f;

  const float scale = 305.0f; // Generous radius covers every edge pixel even from off-center origins!
  const float rot = penBaseRot + cycSec * 0.10f;
  const float cs = cosf(rot);
  const float sn = sinf(rot);

  uint16_t edgeCol = rgb565(12, 20, 34);
  for (int i = 0; i < penTriCount; i++) {
    const PenTri& tr = penTris[i];
    float mx = (tr.ax + tr.bx + tr.cx) / 3.0f;
    float my = (tr.ay + tr.by + tr.cy) / 3.0f;
    float dist = sqrtf(mx * mx + my * my);
    if (dist > maxRad) continue;

    int x0 = (int)(penOriginX + (tr.ax * cs - tr.ay * sn) * scale);
    int y0 = (int)(penOriginY + (tr.ax * sn + tr.ay * cs) * scale);
    int x1 = (int)(penOriginX + (tr.bx * cs - tr.by * sn) * scale);
    int y1 = (int)(penOriginY + (tr.bx * sn + tr.by * cs) * scale);
    int x2 = (int)(penOriginX + (tr.cx * cs - tr.cy * sn) * scale);
    int y2 = (int)(penOriginY + (tr.cx * sn + tr.cy * cs) * scale);

    // Quick bounding cull for offscreen tiles
    if ((x0 < -4 && x1 < -4 && x2 < -4) || (x0 > W + 4 && x1 > W + 4 && x2 > W + 4) ||
        (y0 < -4 && y1 < -4 && y2 < -4) || (y0 > H + 4 && y1 > H + 4 && y2 > H + 4)) {
      continue;
    }

    float wave = 0.5f + 0.5f * sinf(dist * 8.5f - t * 2.6f);
    uint16_t fillCol;
    if (tr.type == 0) {
      // KITES: luminous sunset amber-gold -> warm coral
      uint8_t r = (uint8_t)(200 + wave * 54);
      uint8_t g = (uint8_t)(122 + wave * 88);
      uint8_t b = (uint8_t)(38 + (1.0f - wave) * 65);
      fillCol = rgb565(r, g, b);
    } else {
      // DARTS: electric deep sapphire -> glowing teal-cyan
      uint8_t r = (uint8_t)(22 + wave * 42);
      uint8_t g = (uint8_t)(112 + wave * 124);
      uint8_t b = (uint8_t)(182 + wave * 72);
      fillCol = rgb565(r, g, b);
    }

    canvas.fillTriangle(x0, y0, x1, y1, x2, y2, fillCol);
    // Draw ONLY outer Kite/Dart edges AB & BC (skip shared symmetry diagonal AC!)
    canvas.drawLine(x0, y0, x1, y1, edgeCol);
    canvas.drawLine(x1, y1, x2, y2, edgeCol);
  }

  drawSleepChrome(W, H, "KITES & DARTS");
}

// =============================================================================
// Screensaver 5: TRON Light Cycles (1982 Neon Grid AI Duel)
// =============================================================================
static const int LC_COLS = 60;
static const int LC_ROWS = 46;

struct LightCyclesState {
  bool init = false;
  uint8_t grid[LC_ROWS][LC_COLS]; // 0=empty, 1=cyan trail, 2=orange trail
  int x[2], y[2];
  int dx[2], dy[2];
  bool alive[2];
  int score[2] = {0, 0};
  int boomTimer = 0;
  int boomX = 0, boomY = 0;
  uint16_t boomCol = 0;
  unsigned long lastStepMs = 0;
  unsigned long roundEndMs = 0;
};
static LightCyclesState lc;

static void resetLightCycles(unsigned long nowMs) {
  memset(lc.grid, 0, sizeof(lc.grid));
  lc.x[0] = 12;            lc.y[0] = LC_ROWS / 2;
  lc.dx[0] = 1;            lc.dy[0] = 0;
  lc.x[1] = LC_COLS - 13;  lc.y[1] = LC_ROWS / 2;
  lc.dx[1] = -1;           lc.dy[1] = 0;
  lc.alive[0] = lc.alive[1] = true;
  lc.grid[lc.y[0]][lc.x[0]] = 1;
  lc.grid[lc.y[1]][lc.x[1]] = 2;
  lc.boomTimer = 0;
  lc.roundEndMs = 0;
  lc.lastStepMs = nowMs;
  lc.init = true;
}

static int lcRayClear(int x, int y, int dx, int dy, int maxSteps) {
  int c = 0;
  for (int i = 1; i <= maxSteps; i++) {
    int nx = x + dx * i, ny = y + dy * i;
    if (nx < 0 || nx >= LC_COLS || ny < 0 || ny >= LC_ROWS) break;
    if (lc.grid[ny][nx] != 0) break;
    c++;
  }
  return c;
}

static void lcChooseDir(int p) {
  // Candidates: straight, left 90 deg, right 90 deg
  int candDx[3] = { lc.dx[p], -lc.dy[p],  lc.dy[p] };
  int candDy[3] = { lc.dy[p],  lc.dx[p], -lc.dx[p] };
  int best = 0;
  int bestScore = -9999;

  for (int i = 0; i < 3; i++) {
    int nx = lc.x[p] + candDx[i];
    int ny = lc.y[p] + candDy[i];
    if (nx < 0 || nx >= LC_COLS || ny < 0 || ny >= LC_ROWS || lc.grid[ny][nx] != 0) {
      continue;
    }
    int fwd = lcRayClear(lc.x[p], lc.y[p], candDx[i], candDy[i], 14);
    int sideL = lcRayClear(nx, ny, -candDy[i], candDx[i], 6);
    int sideR = lcRayClear(nx, ny,  candDy[i], -candDx[i], 6);
    int score = fwd * 10 + (sideL + sideR) * 3;
    // Slight preference to hold straight runs unless turning opens much more space
    if (i == 0 && fwd >= 4) score += 14;
    score += (int)(esp_random() % 11);
    if (score > bestScore) {
      bestScore = score;
      best = i;
    }
  }
  if (bestScore > -9000) {
    lc.dx[p] = candDx[best];
    lc.dy[p] = candDy[best];
  }
}

static void drawSaverTronCycles(int W, int H, unsigned long nowMs) {
  const uint16_t bg = rgb565(3, 8, 18);
  canvas.fillScreen(bg);
  if (!lc.init) resetLightCycles(nowMs);

  const int cell = 4;
  const int ox = (W - LC_COLS * cell) / 2;
  const int oy = 26;

  // Classic Tron dark-blue glowing grid background
  uint16_t gridC = rgb565(12, 26, 48);
  for (int gx = 0; gx <= LC_COLS; gx += 6) {
    canvas.drawLine(ox + gx * cell, oy, ox + gx * cell, oy + LC_ROWS * cell, gridC);
  }
  for (int gy = 0; gy <= LC_ROWS; gy += 6) {
    canvas.drawLine(ox, oy + gy * cell, ox + LC_COLS * cell, oy + gy * cell, gridC);
  }
  canvas.drawRect(ox - 1, oy - 1, LC_COLS * cell + 2, LC_ROWS * cell + 2, rgb565(30, 110, 170));

  if (lc.roundEndMs > 0) {
    if (nowMs - lc.roundEndMs >= 1600) {
      resetLightCycles(nowMs);
    }
  } else if (nowMs - lc.lastStepMs >= 55) {
    lc.lastStepMs = nowMs;
    for (int p = 0; p < 2; p++) {
      if (!lc.alive[p]) continue;
      lcChooseDir(p);
      int nx = lc.x[p] + lc.dx[p];
      int ny = lc.y[p] + lc.dy[p];
      if (nx < 0 || nx >= LC_COLS || ny < 0 || ny >= LC_ROWS || lc.grid[ny][nx] != 0) {
        lc.alive[p] = false;
        lc.boomTimer = 18;
        lc.boomX = ox + lc.x[p] * cell + 2;
        lc.boomY = oy + lc.y[p] * cell + 2;
        lc.boomCol = (p == 0) ? rgb565(0, 235, 255) : rgb565(255, 150, 24);
        lc.score[1 - p] = (lc.score[1 - p] + 1) % 100;
        lc.roundEndMs = nowMs;
      } else {
        lc.x[p] = nx;
        lc.y[p] = ny;
        lc.grid[ny][nx] = (uint8_t)(p + 1);
      }
    }
  }

  // Draw glowing neon light ribbons
  uint16_t cCyan   = rgb565(0, 230, 255);
  uint16_t cOrange = rgb565(255, 152, 22);
  for (int r = 0; r < LC_ROWS; r++) {
    for (int c = 0; c < LC_COLS; c++) {
      uint8_t v = lc.grid[r][c];
      if (v == 1)      canvas.fillRect(ox + c * cell, oy + r * cell, cell, cell, cCyan);
      else if (v == 2) canvas.fillRect(ox + c * cell, oy + r * cell, cell, cell, cOrange);
    }
  }

  // Bright cycle heads
  if (lc.alive[0]) canvas.fillCircle(ox + lc.x[0] * cell + 2, oy + lc.y[0] * cell + 2, 3, rgb565(215, 255, 255));
  if (lc.alive[1]) canvas.fillCircle(ox + lc.x[1] * cell + 2, oy + lc.y[1] * cell + 2, 3, rgb565(255, 235, 170));

  // Derezzing radial explosion burst
  if (lc.boomTimer > 0) {
    int rad = (19 - lc.boomTimer) * 2;
    for (int a = 0; a < 8; a++) {
      float ang = a * 0.785398f;
      canvas.drawLine(lc.boomX, lc.boomY,
                      lc.boomX + (int)(cosf(ang) * rad),
                      lc.boomY + (int)(sinf(ang) * rad), lc.boomCol);
    }
    canvas.drawCircle(lc.boomX, lc.boomY, rad / 2, rgb565(255, 255, 255));
    lc.boomTimer--;
  }

  // Scoreboard
  char sb[24];
  snprintf(sb, sizeof(sb), "C:%02d  O:%02d", lc.score[0], lc.score[1]);
  canvas.setTextFont(1);
  canvas.setTextDatum(top_center);
  canvas.setTextColor(rgb565(180, 225, 250), bg);
  canvas.drawString(sb, W / 2, 9);

  drawSleepChrome(W, H, "LIGHT CYCLES");
}

// =============================================================================
// Screensaver 6: Auto-Asteroids (1979 Atari Crisp Vector Graphics!)
// =============================================================================
struct Asteroid {
  bool alive;
  float x, y, vx, vy;
  float angle, vAngle;
  float radius;
  int sizeTier; // 2=large, 1=med, 0=small
  float shape[8];
};
struct AstBullet {
  bool alive;
  float x, y, vx, vy;
  int life;
};
struct AsteroidsState {
  bool init = false;
  Asteroid rocks[16];
  AstBullet bullets[4];
  float shipX = 140.0f, shipY = 120.0f, shipAngle = -1.57f;
  int fireCooldown = 0;
  int boomTimer = 0, boomX = 0, boomY = 0;
  int score = 0;
};
static AsteroidsState ast;

static void spawnAsteroid(int idx, float x, float y, int tier) {
  Asteroid& a = ast.rocks[idx];
  a.alive = true;
  a.x = x; a.y = y;
  float ang = ((float)(esp_random() % 628)) / 100.0f;
  float spd = (tier == 2) ? 0.85f : (tier == 1) ? 1.35f : 1.85f;
  a.vx = cosf(ang) * spd;
  a.vy = sinf(ang) * spd;
  a.angle = ang;
  a.vAngle = ((esp_random() & 1) ? 0.03f : -0.03f) * (3 - tier);
  a.sizeTier = tier;
  a.radius = (tier == 2) ? 19.0f : (tier == 1) ? 12.0f : 7.0f;
  for (int k = 0; k < 8; k++) {
    a.shape[k] = 0.72f + ((float)(esp_random() % 45) / 100.0f);
  }
}

static void resetAsteroidWave(int W, int H) {
  for (int i = 0; i < 16; i++) ast.rocks[i].alive = false;
  for (int i = 0; i < 4; i++) ast.bullets[i].alive = false;
  // Spawn 5 large asteroids around the perimeter safely away from center ship
  for (int i = 0; i < 5; i++) {
    float ang = i * 1.2566f + 0.3f;
    spawnAsteroid(i, W * 0.5f + cosf(ang) * 95.0f, H * 0.5f + sinf(ang) * 78.0f, 2);
  }
  ast.shipX = W * 0.5f;
  ast.shipY = H * 0.5f;
  ast.init = true;
}

static void drawSaverAsteroids(int W, int H, float t) {
  const uint16_t bg = rgb565(2, 4, 10);
  canvas.fillScreen(bg);
  if (!ast.init) resetAsteroidWave(W, H);

  // Move asteroids, wrap edges, and find nearest target to ship
  int aliveCount = 0;
  int nearestIdx = -1;
  float nearestDistSq = 1e9f;

  for (int i = 0; i < 16; i++) {
    Asteroid& a = ast.rocks[i];
    if (!a.alive) continue;
    aliveCount++;
    a.x += a.vx;
    a.y += a.vy;
    a.angle += a.vAngle;
    if (a.x < 10)      a.x = W - 10;
    if (a.x > W - 10)  a.x = 10;
    if (a.y < 22)      a.y = H - 20;
    if (a.y > H - 20)  a.y = 22;

    float dx = a.x - ast.shipX;
    float dy = a.y - ast.shipY;
    float d2 = dx * dx + dy * dy;
    if (d2 < nearestDistSq) {
      nearestDistSq = d2;
      nearestIdx = i;
    }
  }

  if (aliveCount == 0) {
    resetAsteroidWave(W, H);
    return;
  }

  // Smooth autonomous aim at nearest asteroid + fire vector shots
  if (nearestIdx >= 0) {
    float targetAng = atan2f(ast.rocks[nearestIdx].y - ast.shipY,
                             ast.rocks[nearestIdx].x - ast.shipX);
    float diff = targetAng - ast.shipAngle;
    while (diff >  3.14159f) diff -= 6.28318f;
    while (diff < -3.14159f) diff += 6.28318f;
    float turn = (diff > 0.12f) ? 0.12f : (diff < -0.12f) ? -0.12f : diff;
    ast.shipAngle += turn;

    if (ast.fireCooldown > 0) ast.fireCooldown--;
    if (fabsf(diff) < 0.16f && ast.fireCooldown == 0) {
      for (int b = 0; b < 4; b++) {
        if (!ast.bullets[b].alive) {
          ast.bullets[b].alive = true;
          ast.bullets[b].x = ast.shipX + cosf(ast.shipAngle) * 11.0f;
          ast.bullets[b].y = ast.shipY + sinf(ast.shipAngle) * 11.0f;
          ast.bullets[b].vx = cosf(ast.shipAngle) * 5.6f;
          ast.bullets[b].vy = sinf(ast.shipAngle) * 5.6f;
          ast.bullets[b].life = 34;
          ast.fireCooldown = 10;
          break;
        }
      }
    }
  }

  // Update bullets & shatter hit asteroids into smaller fragments!
  for (int b = 0; b < 4; b++) {
    AstBullet& bl = ast.bullets[b];
    if (!bl.alive) continue;
    bl.x += bl.vx;
    bl.y += bl.vy;
    if (--bl.life <= 0 || bl.x < 10 || bl.x > W - 10 || bl.y < 22 || bl.y > H - 20) {
      bl.alive = false;
      continue;
    }
    for (int i = 0; i < 16; i++) {
      Asteroid& a = ast.rocks[i];
      if (!a.alive) continue;
      float dx = bl.x - a.x, dy = bl.y - a.y;
      if (dx * dx + dy * dy <= (a.radius + 3.0f) * (a.radius + 3.0f)) {
        bl.alive = false;
        a.alive = false;
        ast.boomTimer = 9;
        ast.boomX = (int)a.x;
        ast.boomY = (int)a.y;
        ast.score += (a.sizeTier == 2) ? 20 : (a.sizeTier == 1) ? 50 : 100;
        if (a.sizeTier > 0) {
          int spawned = 0;
          for (int s = 0; s < 16 && spawned < 2; s++) {
            if (!ast.rocks[s].alive) {
              spawnAsteroid(s, a.x, a.y, a.sizeTier - 1);
              spawned++;
            }
          }
        }
        break;
      }
    }
  }

  // Draw crisp white/ice-cyan vector asteroids
  uint16_t vecCol = rgb565(210, 236, 255);
  for (int i = 0; i < 16; i++) {
    const Asteroid& a = ast.rocks[i];
    if (!a.alive) continue;
    int px[8], py[8];
    for (int k = 0; k < 8; k++) {
      float ang = a.angle + k * 0.785398f;
      px[k] = (int)(a.x + cosf(ang) * a.radius * a.shape[k]);
      py[k] = (int)(a.y + sinf(ang) * a.radius * a.shape[k]);
    }
    for (int k = 0; k < 8; k++) {
      int nk = (k + 1) % 8;
      canvas.drawLine(px[k], py[k], px[nk], py[nk], vecCol);
    }
  }

  // Draw vector bullets
  for (int b = 0; b < 4; b++) {
    if (ast.bullets[b].alive) {
      canvas.fillCircle((int)ast.bullets[b].x, (int)ast.bullets[b].y, 2, rgb565(255, 240, 120));
    }
  }

  // Vector spark explosion
  if (ast.boomTimer > 0) {
    int r = (10 - ast.boomTimer) * 2;
    for (int k = 0; k < 6; k++) {
      float ang = k * 1.0472f + 0.2f;
      canvas.fillCircle(ast.boomX + (int)(cosf(ang) * r),
                        ast.boomY + (int)(sinf(ang) * r), 1, rgb565(255, 210, 80));
    }
    ast.boomTimer--;
  }

  // Classic Atari triangular vector spaceship + occasional amber thruster flame
  float ca = cosf(ast.shipAngle), sa = sinf(ast.shipAngle);
  int nx = (int)(ast.shipX + ca * 12.0f), ny = (int)(ast.shipY + sa * 12.0f);
  int lx = (int)(ast.shipX + cosf(ast.shipAngle + 2.45f) * 10.0f);
  int ly = (int)(ast.shipY + sinf(ast.shipAngle + 2.45f) * 10.0f);
  int rx = (int)(ast.shipX + cosf(ast.shipAngle - 2.45f) * 10.0f);
  int ry = (int)(ast.shipY + sinf(ast.shipAngle - 2.45f) * 10.0f);
  int bx = (int)(ast.shipX - ca * 5.0f), by = (int)(ast.shipY - sa * 5.0f);
  uint16_t shipCol = rgb565(0, 240, 255);
  canvas.drawLine(nx, ny, lx, ly, shipCol);
  canvas.drawLine(nx, ny, rx, ry, shipCol);
  canvas.drawLine(lx, ly, bx, by, shipCol);
  canvas.drawLine(rx, ry, bx, by, shipCol);
  if (sinf(t * 11.0f) > 0.3f) {
    int fx = (int)(ast.shipX - ca * 13.0f), fy = (int)(ast.shipY - sa * 13.0f);
    canvas.drawLine(bx, by, fx, fy, rgb565(255, 165, 35));
  }

  char sc[20];
  snprintf(sc, sizeof(sc), "%05d", ast.score % 100000);
  canvas.setTextFont(1);
  canvas.setTextDatum(top_center);
  canvas.setTextColor(rgb565(180, 225, 250), bg);
  canvas.drawString(sc, W / 2, 9);

  drawSleepChrome(W, H, "ASTEROIDS");
}

// =============================================================================
// Screensaver 7: Dancing Goose (Real goose.png Boogying on a Disco Floor!)
// =============================================================================
static LGFX_Sprite gooseSprite;
static bool gooseSpriteReady = false;

static void ensureGooseSprite() {
  if (gooseSpriteReady) return;
  gooseSprite.setColorDepth(16);
  gooseSprite.setPsram(true); // Keep 23 KB sprite cleanly in Octal PSRAM
  if (gooseSprite.createSprite(GOOSE_SPRITE_W, GOOSE_SPRITE_H)) {
    gooseSprite.setSwapBytes(true);
    gooseSprite.pushImage(0, 0, GOOSE_SPRITE_W, GOOSE_SPRITE_H, GOOSE_SPRITE_565);
    gooseSprite.setPivot(GOOSE_SPRITE_W * 0.5f, GOOSE_SPRITE_H - 10.0f);
    gooseSpriteReady = true;
  }
}

static void drawMusicNote(int x, int y, uint16_t col) {
  canvas.fillEllipse(x, y, 4, 3, col);
  canvas.fillRect(x + 3, y - 12, 2, 12, col);
  canvas.fillRect(x + 3, y - 12, 7, 3, col);
}

static void drawSaverGoose(int W, int H, float t) {
  const uint16_t bg = rgb565(12, 8, 28);
  canvas.fillScreen(bg);
  ensureGooseSprite();

  // Pulsing disco beat (~126 BPM -> 2.1 beats/sec)
  float beat = t * 2.1f;
  int beatIdx = (int)beat;
  float beatFrac = beat - (float)beatIdx;
  float bounce = sinf(beatFrac * 3.14159265f); // 0 -> 1 -> 0 per beat

  // Sweeping retro disco spotlight beams from top corners
  int beamX1 = (int)(W * 0.5f + sinf(t * 1.9f) * 85.0f);
  int beamX2 = (int)(W * 0.5f - cosf(t * 1.5f) * 85.0f);
  canvas.fillTriangle(26, 22, beamX1 - 36, H - 24, beamX1 + 36, H - 24, rgb565(32, 18, 66));
  canvas.fillTriangle(W - 26, 22, beamX2 - 36, H - 24, beamX2 + 36, H - 24, rgb565(16, 44, 68));

  // Colorful pulsing disco dancefloor tiles (y = 172..220)
  uint16_t tilePal[5] = {
    rgb565(255, 65, 165), rgb565(0, 220, 255), rgb565(255, 200, 40),
    rgb565(145, 85, 255), rgb565(45, 240, 160)
  };
  for (int row = 0; row < 2; row++) {
    int ty = 174 + row * 20;
    for (int col = 0; col < 7; col++) {
      int tx = 20 + col * 34;
      int ci = (col + row * 2 + beatIdx) % 5;
      uint16_t tc = ((col + row + beatIdx) & 1) ? tilePal[ci] : rgb565(26, 20, 48);
      canvas.fillRoundRect(tx, ty, 30, 16, 3, tc);
    }
  }

  // Floating musical notes bobbing to the beat
  for (int n = 0; n < 4; n++) {
    float phase = fmodf(t * 0.55f + n * 0.25f, 1.0f);
    int nx = ((n & 1) ? 46 : (W - 52)) + (int)(sinf(t * 3.5f + n * 1.7f) * 14.0f);
    int ny = 160 - (int)(phase * 112.0f);
    drawMusicNote(nx, ny, tilePal[(n + beatIdx) % 5]);
  }

  // Real goose.png boogying with juicy squash-and-stretch, rhythmic tilt, and 2-beat flip!
  if (gooseSpriteReady) {
    bool flipX = ((beatIdx / 2) & 1) != 0;
    float swayX = sinf(t * 2.1f * 3.14159265f * 0.5f) * 28.0f;
    float hopY  = bounce * 18.0f;
    float tilt  = sinf(t * 2.1f * 3.14159265f) * 14.0f;
    float scY   = 0.90f + bounce * 0.16f;
    float scX   = (1.10f - bounce * 0.14f) * (flipX ? -1.0f : 1.0f);

    float gx = W * 0.5f + swayX;
    float gy = 182.0f - hopY;

    // Ground shadow ellipse under dancing goose feet
    int shW = (int)(36.0f - bounce * 10.0f);
    canvas.fillEllipse((int)gx, 186, shW, 6, rgb565(18, 12, 34));

    gooseSprite.pushRotateZoom(&canvas, gx, gy, tilt, scX, scY, (uint16_t)GOOSE_TRANSPARENT_565);
  }

  drawSleepChrome(W, H, "DANCING GOOSE");
}

// Randomized cycling across all 8 screensavers (never repeats the same saver back-to-back!)
static unsigned long lastSaverEpochMs = 0;
static unsigned long lastSaverSwapMs = 0;
static int activeSaverIdx = 0;

static void drawSleepScreensaver(const UiSharedState& st, unsigned long nowMs) {
  const int W = canvas.width();
  const int H = canvas.height();

  if (lastSaverEpochMs != st.sleepEnterMs) {
    lastSaverEpochMs = st.sleepEnterMs;
    lastSaverSwapMs = nowMs;
    penCycleStartMs = 0; // Fresh random origin every time Penrose starts
    activeSaverIdx = (st.sleepStartSaver >= 0 && st.sleepStartSaver < NUM_SCREENSAVERS)
                         ? st.sleepStartSaver
                         : (int)(esp_random() % NUM_SCREENSAVERS);
  } else if (nowMs - lastSaverSwapMs >= 30000UL) {
    lastSaverSwapMs = nowMs;
    int next = (int)(esp_random() % (NUM_SCREENSAVERS - 1));
    if (next >= activeSaverIdx) next++;
    activeSaverIdx = next;
    if (activeSaverIdx == 4) penCycleStartMs = 0;
  }

  float t = nowMs * 0.001f;
  switch (activeSaverIdx) {
    case 0: drawSaverStarfield(W, H, t); break;
    case 1: drawSaverPong(W, H); break;
    case 2: drawSaverInvaders(W, H, nowMs); break;
    case 3: drawSaverGeometry(W, H, t); break;
    case 4: drawSaverPenrose(W, H, t); break;
    case 5: drawSaverTronCycles(W, H, nowMs); break;
    case 6: drawSaverAsteroids(W, H, t); break;
    case 7:
    default: drawSaverGoose(W, H, t); break;
  }
}

// =============================================================================
// BACKGROUND RENDER TASK (CORE 0, PRIORITY 1)
// =============================================================================
static void displayRenderTask(void* param) {
  (void)param;
  static UiSharedState snapshot;
  while (true) {
    portENTER_CRITICAL(&uiMux);
    snapshot = uiShared;
    portEXIT_CRITICAL(&uiMux);

    unsigned long nowMs = millis();
    if (nowMs - anim.lastRssiPollMs >= 1000 || anim.lastRssiPollMs == 0) {
      anim.cachedRssi = (WiFi.status() == WL_CONNECTED) ? WiFi.RSSI() : -100;
      anim.lastRssiPollMs = nowMs;
    }

    if (snapshot.state == FACE_SLEEP) {
      drawSleepScreensaver(snapshot, nowMs);
    } else if (snapshot.screen == SCREEN_INFO) {
      drawInfoScreen(snapshot);
    } else {
      drawFaceFrame(snapshot, nowMs);
    }
    canvas.pushSprite(0, 0);

    vTaskDelay(pdMS_TO_TICKS(33));
  }
}

bool displayFaceInit() {
  Serial.println("[TFT] Initializing 240x280 ST7789V2 (SPI2: CLK=1 MOSI=2 RST=3 DC=43 CS=44)...");
  tft.init();
  tft.setRotation(TFT_ROTATION);
  tft.fillScreen(TFT_BLACK);

  canvas.setColorDepth(16);
  canvas.setPsram(true); // Invariant 4: keep 134 KB RGB565 sprite strictly in Octal PSRAM
  if (!canvas.createSprite(tft.width(), tft.height())) {
    Serial.println("[TFT] ERROR: Failed to allocate PSRAM sprite!");
    return false;
  }

  displayReady = true;
  Serial.printf("[TFT] Ready (%dx%d, PSRAM sprite) | Free Internal Heap: %u bytes | Free PSRAM: %u bytes\n",
                tft.width(), tft.height(),
                heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                ESP.getFreePsram());

  static UiSharedState initSnap;
  portENTER_CRITICAL(&uiMux);
  initSnap = uiShared;
  portEXIT_CRITICAL(&uiMux);
  drawFaceFrame(initSnap, millis());
  canvas.pushSprite(0, 0);

  BaseType_t ok = xTaskCreatePinnedToCore(
      displayRenderTask, "display_face", 6144, nullptr, 1, nullptr, 0);
  if (ok != pdPASS) {
    Serial.println("[TFT] ERROR: Failed to start displayRenderTask!");
    return false;
  }
  return true;
}
