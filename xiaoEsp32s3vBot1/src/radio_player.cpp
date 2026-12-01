#include "radio_player.h"

#include <WiFi.h>
#include <WiFiClient.h>
#include <MP3DecoderHelix.h>
#include <math.h>
#include <string.h>

using namespace libhelix;

static inline int16_t radioSoftLimit(int16_t s, float gain) {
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

struct RadioMp3Ctx {
  i2s_port_t speakerPort;
  float gain;
  int currentRate;
  void (*onLevel)(float);
};
static RadioMp3Ctx gRadioCtx;

static void radioPcmCallback(MP3FrameInfo &info, short *pcm_buffer, size_t len, void *ref) {
  (void)ref;
  if (!pcm_buffer || len == 0) return;

  if (info.samprate >= 8000 && info.samprate <= 48000 && info.samprate != gRadioCtx.currentRate) {
    i2s_set_clk(gRadioCtx.speakerPort, (uint32_t)info.samprate,
                I2S_BITS_PER_SAMPLE_16BIT, I2S_CHANNEL_MONO);
    gRadioCtx.currentRate = info.samprate;
    Serial.printf("[RADIO fmt] %d Hz, %d ch, %d kbps\n",
                  info.samprate, info.nChans, info.bitrate / 1000);
  }

  size_t monoCount = 0;
  uint64_t absSum = 0;
  if (info.nChans == 2) {
    // Downmix stereo -> mono so both channels of 80s tracks come through the single speaker!
    monoCount = len / 2;
    for (size_t i = 0; i < monoCount; i++) {
      int32_t mix = ((int32_t)pcm_buffer[i * 2] + (int32_t)pcm_buffer[i * 2 + 1]) >> 1;
      int16_t s = radioSoftLimit((int16_t)mix, gRadioCtx.gain);
      pcm_buffer[i] = s;
      absSum += (s < 0) ? (uint32_t)(-(int32_t)s) : (uint32_t)s;
    }
  } else {
    monoCount = len;
    for (size_t i = 0; i < monoCount; i++) {
      int16_t s = radioSoftLimit((int16_t)pcm_buffer[i], gRadioCtx.gain);
      pcm_buffer[i] = s;
      absSum += (s < 0) ? (uint32_t)(-(int32_t)s) : (uint32_t)s;
    }
  }

  if (gRadioCtx.onLevel && monoCount > 0) {
    gRadioCtx.onLevel((float)absSum / (float)monoCount);
  }

  size_t bw = 0;
  i2s_write(gRadioCtx.speakerPort, pcm_buffer, monoCount * sizeof(int16_t), &bw, portMAX_DELAY);
}

static bool sendIcecastGetAndParseHeaders(Client& client, const char* host, uint16_t port,
                                          const char* path, int& outMetaInt) {
  outMetaInt = 0;
  if (port == 80 || port == 443) {
    client.printf("GET %s HTTP/1.1\r\n"
                  "Host: %s\r\n"
                  "User-Agent: TARS-ESP32S3/1.0\r\n"
                  "Icy-MetaData: 1\r\n"
                  "Connection: close\r\n\r\n",
                  path, host);
  } else {
    client.printf("GET %s HTTP/1.1\r\n"
                  "Host: %s:%u\r\n"
                  "User-Agent: TARS-ESP32S3/1.0\r\n"
                  "Icy-MetaData: 1\r\n"
                  "Connection: close\r\n\r\n",
                  path, host, (unsigned int)port);
  }

  unsigned long t0 = millis();
  while (!client.available() && millis() - t0 < 6000) {
    delay(10);
  }
  if (!client.available()) {
    Serial.println("[RADIO] Timeout waiting for Icecast headers.");
    client.stop();
    return false;
  }

  bool okStatus = false;
  while (client.connected() && millis() - t0 < 7000) {
    String line = client.readStringUntil('\n');
    line.trim();
    if (line.length() == 0) break; // End of headers
    if (line.startsWith("HTTP/") || line.startsWith("ICY ")) {
      Serial.printf("[RADIO] %s\n", line.c_str());
      if (line.indexOf("200") >= 0) okStatus = true;
    } else {
      String low = line;
      low.toLowerCase();
      if (low.startsWith("icy-metaint:")) {
        outMetaInt = line.substring(12).toInt();
        Serial.printf("[RADIO] icy-metaint = %d bytes\n", outMetaInt);
      }
    }
  }

  if (!okStatus) {
    client.stop();
    return false;
  }
  return true;
}

static bool connectSomaHost(WiFiClient& client, const char* host, const char* path, int& outMetaInt) {
  Serial.printf("[RADIO] Connecting to http://%s%s ...\n", host, path);
  if (!client.connect(host, 80, 5000)) {
    Serial.printf("[RADIO] TCP connect failed to %s\n", host);
    return false;
  }
  return sendIcecastGetAndParseHeaders(client, host, 80, path, outMetaInt);
}

static void parseAndEmitIcyTitle(const char* metaBuf, int metaLen, void (*onTitle)(const char*)) {
  if (!onTitle || !metaBuf || metaLen <= 0) return;
  String s = String(metaBuf).substring(0, metaLen);
  int idx = s.indexOf("StreamTitle='");
  if (idx < 0) return;
  int start = idx + 13;
  int end = s.indexOf("';", start);
  if (end < 0) end = s.indexOf("'", start);
  if (end <= start) return;
  String title = s.substring(start, end);
  title.trim();
  if (title.length() > 0) {
    Serial.printf("[RADIO] Now Playing: %s\n", title.c_str());
    onTitle(title.c_str());
  }
}

static bool pumpConnectedIcecastStream(Client& client,
                                       int icyMetaInt,
                                       const char* stationName,
                                       i2s_port_t speakerPort,
                                       uint8_t* psramBuf,
                                       size_t bufSize,
                                       float amplification,
                                       void (*onLevel)(float),
                                       void (*onTitle)(const char* title),
                                       bool (*shouldStop)()) {
  gRadioCtx.speakerPort = speakerPort;
  gRadioCtx.gain = amplification;
  gRadioCtx.currentRate = 0;
  gRadioCtx.onLevel = onLevel;

  MP3DecoderHelix* mp3 = new MP3DecoderHelix();
  if (!mp3) {
    Serial.println("[RADIO] ERROR: Failed to allocate MP3DecoderHelix!");
    client.stop();
    return false;
  }
  mp3->setDataCallback(radioPcmCallback);
  mp3->begin();

  if (onTitle) {
    String banner = String(stationName ? stationName : "Radio") + " (B/Clap stops)";
    onTitle(banner.c_str());
  }

  // Icecast metadata parser state
  int bytesUntilMeta = icyMetaInt;
  enum MetaState { META_AUDIO, META_LEN, META_BODY };
  MetaState mState = META_AUDIO;
  int metaBytesLeft = 0;
  int metaWriteIdx = 0;
  char metaBuf[512];

  const size_t readCap = (bufSize > 2048) ? 2048 : bufSize;
  unsigned long lastDataMs = millis();

  while (client.connected() || client.available() > 0) {
    if (shouldStop && shouldStop()) {
      Serial.println("[RADIO] Stop requested — returning to chat mode.");
      break;
    }

    int avail = client.available();
    if (avail <= 0) {
      if (millis() - lastDataMs > 6000) {
        Serial.println("[RADIO] Stream stalled (>6s), disconnecting.");
        break;
      }
      delay(4);
      continue;
    }
    lastDataMs = millis();

    if (icyMetaInt <= 0) {
      size_t toRead = ((size_t)avail > readCap) ? readCap : (size_t)avail;
      int got = client.read(psramBuf, toRead);
      if (got > 0) mp3->write(psramBuf, (size_t)got);
      continue;
    }

    // Interleaved Icecast audio + metadata framing
    if (mState == META_AUDIO) {
      size_t toRead = (size_t)avail;
      if (toRead > readCap) toRead = readCap;
      if ((int)toRead > bytesUntilMeta) toRead = (size_t)bytesUntilMeta;
      int got = client.read(psramBuf, toRead);
      if (got > 0) {
        mp3->write(psramBuf, (size_t)got);
        bytesUntilMeta -= got;
        if (bytesUntilMeta <= 0) {
          mState = META_LEN;
        }
      }
    } else if (mState == META_LEN) {
      int lb = client.read();
      if (lb >= 0) {
        metaBytesLeft = lb * 16;
        metaWriteIdx = 0;
        if (metaBytesLeft == 0) {
          bytesUntilMeta = icyMetaInt;
          mState = META_AUDIO;
        } else {
          mState = META_BODY;
        }
      }
    } else { // META_BODY
      int toRead = (avail < metaBytesLeft) ? avail : metaBytesLeft;
      uint8_t tmp[64];
      if (toRead > (int)sizeof(tmp)) toRead = (int)sizeof(tmp);
      int got = client.read(tmp, toRead);
      if (got > 0) {
        for (int i = 0; i < got; i++) {
          if (metaWriteIdx < (int)sizeof(metaBuf) - 1) {
            metaBuf[metaWriteIdx++] = (char)tmp[i];
          }
        }
        metaBytesLeft -= got;
        if (metaBytesLeft <= 0) {
          metaBuf[metaWriteIdx] = '\0';
          parseAndEmitIcyTitle(metaBuf, metaWriteIdx, onTitle);
          bytesUntilMeta = icyMetaInt;
          mState = META_AUDIO;
        }
      }
    }
  }

  mp3->flush();
  mp3->end();
  delete mp3;
  client.stop();

  if (onLevel) onLevel(0.0f);
  return true;
}

bool radioPlaySomaFM(const char* streamPath,
                     const char* stationName,
                     i2s_port_t speakerPort,
                     uint8_t* psramBuf,
                     size_t bufSize,
                     float amplification,
                     void (*onLevel)(float),
                     void (*onTitle)(const char* title),
                     bool (*shouldStop)()) {
  if (WiFi.status() != WL_CONNECTED || !psramBuf || bufSize < 512 || !streamPath || !streamPath[0]) {
    return false;
  }

  static const char* hosts[4] = {"ice2.somafm.com", "ice1.somafm.com", "ice4.somafm.com", "ice5.somafm.com"};

  WiFiClient client;
  int icyMetaInt = 0;
  bool connected = false;
  for (int h = 0; h < 4; h++) {
    if (connectSomaHost(client, hosts[h], streamPath, icyMetaInt)) {
      connected = true;
      break;
    }
  }
  if (!connected) {
    Serial.printf("[RADIO] ERROR: Could not connect to any SomaFM server for %s.\n", streamPath);
    return false;
  }

  return pumpConnectedIcecastStream(client, icyMetaInt, stationName,
                                    speakerPort, psramBuf, bufSize,
                                    amplification, onLevel, onTitle, shouldStop);
}

bool radioPlaySomaFM80s(i2s_port_t speakerPort,
                        uint8_t* psramBuf,
                        size_t bufSize,
                        float amplification,
                        void (*onLevel)(float),
                        void (*onTitle)(const char* title),
                        bool (*shouldStop)()) {
  return radioPlaySomaFM("/u80s-128-mp3", "SomaFM Underground 80s",
                         speakerPort, psramBuf, bufSize,
                         amplification, onLevel, onTitle, shouldStop);
}
