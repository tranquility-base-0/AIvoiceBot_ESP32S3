#pragma once

#include <Arduino.h>
#include <driver/i2s.h>

// Initializes LittleFS and logs available audio files in /sfx.
bool sfxInit();

// Plays a WAV or MP3 clip from LittleFS (e.g., name="r2d2" -> "/sfx/r2d2.wav",
// name="clip1" -> "/sfx/clip1.mp3"). Automatically detects .wav vs .mp3.
// Caller is responsible for mic gating (Invariant 5) before/after playback.
bool sfxPlayClip(const char* name,
                 i2s_port_t speakerPort,
                 uint8_t* psramBuf,
                 size_t bufSize,
                 float amplification,
                 void (*onLevel)(float) = nullptr,
                 void (*onPump)() = nullptr,
                 bool (*shouldStop)() = nullptr);
