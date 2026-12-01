#pragma once

#include <Arduino.h>
#include <driver/i2s.h>

// Streams a SomaFM Icecast channel (plain HTTP MP3, zero TLS overhead!) with live
// Icecast StreamTitle metadata updates until shouldStop() returns true or stream drops.
// Deepgram WSS should be paused before calling so full SRAM is available and STT spend = $0.
bool radioPlaySomaFM(const char* streamPath,
                     const char* stationName,
                     i2s_port_t speakerPort,
                     uint8_t* psramBuf,
                     size_t bufSize,
                     float amplification,
                     void (*onLevel)(float),
                     void (*onTitle)(const char* title),
                     bool (*shouldStop)());

// Convenience wrapper for SomaFM Underground 80s
bool radioPlaySomaFM80s(i2s_port_t speakerPort,
                        uint8_t* psramBuf,
                        size_t bufSize,
                        float amplification,
                        void (*onLevel)(float),
                        void (*onTitle)(const char* title),
                        bool (*shouldStop)());
