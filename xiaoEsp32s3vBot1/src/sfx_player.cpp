#include "sfx_player.h"

#include <LittleFS.h>
#include <MP3DecoderHelix.h>
#include <math.h>
#include <string.h>

using namespace libhelix;

static bool fsMounted = false;

static inline int16_t sfxSoftLimit(int16_t s, float gain) {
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

bool sfxInit() {
  if (!LittleFS.begin(true)) {
    Serial.println("[SFX] ERROR: Failed to mount LittleFS!");
    fsMounted = false;
    return false;
  }
  fsMounted = true;
  Serial.printf("[SFX] LittleFS mounted | Total: %u bytes | Used: %u bytes\n",
                (unsigned int)LittleFS.totalBytes(),
                (unsigned int)LittleFS.usedBytes());

  File dir = LittleFS.open("/sfx");
  if (dir && dir.isDirectory()) {
    File entry = dir.openNextFile();
    while (entry) {
      Serial.printf("[SFX] Found clip: /sfx/%s (%u bytes)\n",
                    entry.name(), (unsigned int)entry.size());
      entry.close();
      entry = dir.openNextFile();
    }
    dir.close();
  } else {
    Serial.println("[SFX] Note: /sfx directory not present yet (run uploadfs).");
  }
  return true;
}

// =============================================================================
// MP3 PLAYBACK FROM LITTLEFS VIA LIBHELIX (DYNAMIC LIFECYCLE — 0 IDLE SRAM!)
// =============================================================================
struct SfxMp3Ctx {
  i2s_port_t speakerPort;
  float gain;
  int currentRate;
  size_t totalPcmBytes;
  void (*onLevel)(float);
};
static SfxMp3Ctx gMp3Ctx;

static void sfxMp3PcmCallback(MP3FrameInfo &info, short *pcm_buffer, size_t len, void *ref) {
  (void)ref;
  if (!pcm_buffer || len == 0) return;

  if (info.samprate >= 8000 && info.samprate <= 48000 && info.samprate != gMp3Ctx.currentRate) {
    i2s_set_clk(gMp3Ctx.speakerPort, (uint32_t)info.samprate,
                I2S_BITS_PER_SAMPLE_16BIT, I2S_CHANNEL_MONO);
    gMp3Ctx.currentRate = info.samprate;
    Serial.printf("[SFX MP3 fmt] %d Hz, %d ch\n", info.samprate, info.nChans);
  }

  size_t monoCount = 0;
  uint64_t absSum = 0;
  if (info.nChans == 2) {
    monoCount = len / 2;
    for (size_t i = 0; i < monoCount; i++) {
      int32_t mix = ((int32_t)pcm_buffer[i * 2] + (int32_t)pcm_buffer[i * 2 + 1]) >> 1;
      int16_t s = sfxSoftLimit((int16_t)mix, gMp3Ctx.gain);
      pcm_buffer[i] = s;
      absSum += (s < 0) ? (uint32_t)(-(int32_t)s) : (uint32_t)s;
    }
  } else {
    monoCount = len;
    for (size_t i = 0; i < monoCount; i++) {
      int16_t s = sfxSoftLimit((int16_t)pcm_buffer[i], gMp3Ctx.gain);
      pcm_buffer[i] = s;
      absSum += (s < 0) ? (uint32_t)(-(int32_t)s) : (uint32_t)s;
    }
  }

  if (gMp3Ctx.onLevel && monoCount > 0) {
    gMp3Ctx.onLevel((float)absSum / (float)monoCount);
  }

  size_t bw = 0;
  i2s_write(gMp3Ctx.speakerPort, pcm_buffer, monoCount * sizeof(int16_t), &bw, portMAX_DELAY);
  gMp3Ctx.totalPcmBytes += bw;
}

static bool playLittleFsMp3(File& f, const String& path,
                            i2s_port_t speakerPort, uint8_t* psramBuf, size_t bufSize,
                            float amplification, void (*onLevel)(float),
                            void (*onPump)(), bool (*shouldStop)()) {
  Serial.printf("[SFX] Playing MP3 %s (%u bytes)...\n", path.c_str(), (unsigned int)f.size());

  gMp3Ctx.speakerPort = speakerPort;
  gMp3Ctx.gain = amplification;
  gMp3Ctx.currentRate = 0;
  gMp3Ctx.totalPcmBytes = 0;
  gMp3Ctx.onLevel = onLevel;

  MP3DecoderHelix* mp3 = new MP3DecoderHelix();
  if (!mp3) {
    Serial.println("[SFX] ERROR: Out of memory for MP3DecoderHelix!");
    return false;
  }
  mp3->setDataCallback(sfxMp3PcmCallback);
  mp3->begin();

  const size_t chunkMax = (bufSize > 1024) ? 1024 : bufSize;
  unsigned long lastPumpMs = millis();

  while (f.available()) {
    if (shouldStop && shouldStop()) {
      Serial.println("[SFX] MP3 playback interrupted.");
      break;
    }
    if (onPump && (millis() - lastPumpMs >= 200)) {
      onPump();
      lastPumpMs = millis();
    }
    size_t n = f.read(psramBuf, chunkMax);
    if (n == 0) break;
    mp3->write(psramBuf, n);
  }

  mp3->flush();
  mp3->end();
  delete mp3;

  if (onLevel) onLevel(0.0f);
  Serial.printf("[SFX] Finished MP3 %s (%u PCM bytes)\n",
                path.c_str(), (unsigned int)gMp3Ctx.totalPcmBytes);
  return (gMp3Ctx.totalPcmBytes > 0);
}

// =============================================================================
// WAV PLAYBACK FROM LITTLEFS (INVARIANTS 1 & 2)
// =============================================================================
enum SfxWavState {
  SFX_WAV_SCAN,
  SFX_WAV_FMT_SIZE,
  SFX_WAV_FMT_BODY,
  SFX_WAV_DATA_SIZE,
  SFX_WAV_PCM
};

static bool playLittleFsWav(File& f, const String& path,
                            i2s_port_t speakerPort, uint8_t* psramBuf, size_t bufSize,
                            float amplification, void (*onLevel)(float),
                            void (*onPump)(), bool (*shouldStop)()) {
  Serial.printf("[SFX] Playing WAV %s (%u bytes)...\n", path.c_str(), (unsigned int)f.size());

  SfxWavState state = SFX_WAV_SCAN;
  uint8_t win[4] = {0, 0, 0, 0};
  uint8_t sizeBuf[4] = {0, 0, 0, 0};
  uint8_t sizeIdx = 0;
  uint32_t fmtSize = 0;
  uint32_t fmtRead = 0;
  uint8_t fmtBody[16] = {0};
  uint8_t dataSizeRead = 0;
  uint32_t dataBytesRemaining = 0xFFFFFFFF;
  bool hasDataLimit = false;

  uint8_t carryByte = 0;
  bool hasCarry = false;
  size_t totalPcmWritten = 0;
  unsigned long lastPumpMs = millis();

  const size_t maxRead = (bufSize > 2050) ? 2048 : (bufSize - 2);

  while (f.available()) {
    if (shouldStop && shouldStop()) {
      Serial.println("[SFX] WAV playback interrupted.");
      break;
    }
    if (onPump && (millis() - lastPumpMs >= 200)) {
      onPump();
      lastPumpMs = millis();
    }

    size_t n = f.read(psramBuf + 1, maxRead);
    if (n == 0) break;

    size_t idx = 0;
    const uint8_t* raw = psramBuf + 1;

    while (idx < n && state != SFX_WAV_PCM) {
      uint8_t b = raw[idx++];
      switch (state) {
        case SFX_WAV_SCAN:
          win[0] = win[1]; win[1] = win[2]; win[2] = win[3]; win[3] = b;
          if (win[0] == 'f' && win[1] == 'm' && win[2] == 't' && win[3] == ' ') {
            sizeIdx = 0;
            state = SFX_WAV_FMT_SIZE;
          } else if (win[0] == 'd' && win[1] == 'a' && win[2] == 't' && win[3] == 'a') {
            dataSizeRead = 0;
            state = SFX_WAV_DATA_SIZE;
          }
          break;

        case SFX_WAV_FMT_SIZE:
          sizeBuf[sizeIdx++] = b;
          if (sizeIdx == 4) {
            fmtSize = (uint32_t)sizeBuf[0] | ((uint32_t)sizeBuf[1] << 8) |
                      ((uint32_t)sizeBuf[2] << 16) | ((uint32_t)sizeBuf[3] << 24);
            fmtRead = 0;
            state = (fmtSize > 0) ? SFX_WAV_FMT_BODY : SFX_WAV_SCAN;
          }
          break;

        case SFX_WAV_FMT_BODY:
          if (fmtRead < sizeof(fmtBody)) fmtBody[fmtRead] = b;
          fmtRead++;
          if (fmtRead >= fmtSize) {
            if (fmtSize >= 16) {
              uint16_t channels = (uint16_t)fmtBody[2] | ((uint16_t)fmtBody[3] << 8);
              uint32_t rate = (uint32_t)fmtBody[4] | ((uint32_t)fmtBody[5] << 8) |
                              ((uint32_t)fmtBody[6] << 16) | ((uint32_t)fmtBody[7] << 24);
              uint16_t bits = (uint16_t)fmtBody[14] | ((uint16_t)fmtBody[15] << 8);
              Serial.printf("[SFX fmt] %u Hz, %u ch, %u bit\n", rate, channels, bits);
              if (rate >= 8000 && rate <= 48000 && bits == 16) {
                i2s_set_clk(speakerPort, rate, I2S_BITS_PER_SAMPLE_16BIT,
                            (channels == 2) ? I2S_CHANNEL_STEREO : I2S_CHANNEL_MONO);
              }
            }
            memset(win, 0, sizeof(win));
            state = SFX_WAV_SCAN;
          }
          break;

        case SFX_WAV_DATA_SIZE:
          sizeBuf[dataSizeRead++] = b;
          if (dataSizeRead == 4) {
            uint32_t ds = (uint32_t)sizeBuf[0] | ((uint32_t)sizeBuf[1] << 8) |
                          ((uint32_t)sizeBuf[2] << 16) | ((uint32_t)sizeBuf[3] << 24);
            if (ds > 0 && ds != 0xFFFFFFFF) {
              dataBytesRemaining = ds;
              hasDataLimit = true;
            }
            state = SFX_WAV_PCM;
          }
          break;

        case SFX_WAV_PCM:
          break;
      }
    }

    if (state != SFX_WAV_PCM || idx >= n) continue;

    size_t pcmLen = n - idx;
    if (hasDataLimit) {
      if (dataBytesRemaining == 0) break;
      if (pcmLen > dataBytesRemaining) pcmLen = dataBytesRemaining;
      dataBytesRemaining -= pcmLen;
    }

    uint8_t* dst = psramBuf;
    size_t outLen = 0;
    if (hasCarry) {
      dst[0] = carryByte;
      memmove(dst + 1, raw + idx, pcmLen);
      outLen = pcmLen + 1;
      hasCarry = false;
    } else {
      memmove(dst, raw + idx, pcmLen);
      outLen = pcmLen;
    }

    if (outLen & 1) {
      carryByte = dst[outLen - 1];
      hasCarry = true;
      outLen &= ~((size_t)1);
    }
    if (outLen == 0) continue;

    int16_t* samples = (int16_t*)dst;
    size_t sampleCount = outLen / 2;
    uint64_t absSum = 0;
    for (size_t i = 0; i < sampleCount; i++) {
      int16_t s = sfxSoftLimit(samples[i], amplification);
      samples[i] = s;
      absSum += (s < 0) ? (uint32_t)(-(int32_t)s) : (uint32_t)s;
    }
    if (onLevel && sampleCount > 0) {
      onLevel((float)absSum / (float)sampleCount);
    }

    size_t bw = 0;
    i2s_write(speakerPort, dst, outLen, &bw, portMAX_DELAY);
    totalPcmWritten += bw;
  }

  if (onLevel) onLevel(0.0f);
  Serial.printf("[SFX] Finished WAV %s (%u PCM bytes)\n", path.c_str(), (unsigned int)totalPcmWritten);
  return (totalPcmWritten > 0);
}

bool sfxPlayClip(const char* name,
                 i2s_port_t speakerPort,
                 uint8_t* psramBuf,
                 size_t bufSize,
                 float amplification,
                 void (*onLevel)(float),
                 void (*onPump)(),
                 bool (*shouldStop)()) {
  if (!fsMounted || !name || !name[0] || !psramBuf || bufSize < 64) {
    return false;
  }

  String path;
  if (name[0] == '/') {
    path = String(name);
  } else {
    String clean = String(name);
    clean.trim();
    clean.toLowerCase();
    if (clean.endsWith(".wav") || clean.endsWith(".mp3")) {
      path = "/sfx/" + clean;
    } else {
      // Auto-resolve .mp3 or .wav in /sfx/
      String mp3Path = "/sfx/" + clean + ".mp3";
      String wavPath = "/sfx/" + clean + ".wav";
      path = LittleFS.exists(mp3Path) ? mp3Path : wavPath;
    }
  }

  File f = LittleFS.open(path, "r");
  if (!f || f.isDirectory()) {
    Serial.printf("[SFX] Clip not found: %s\n", path.c_str());
    if (f) f.close();
    return false;
  }

  bool ok = false;
  if (path.endsWith(".mp3")) {
    ok = playLittleFsMp3(f, path, speakerPort, psramBuf, bufSize,
                         amplification, onLevel, onPump, shouldStop);
  } else {
    ok = playLittleFsWav(f, path, speakerPort, psramBuf, bufSize,
                         amplification, onLevel, onPump, shouldStop);
  }
  f.close();
  return ok;
}
