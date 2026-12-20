#pragma once

#include <Arduino.h>

// INMP441 wiring (ESP32-S3 N16R8). L/R is tied to GND, so the mic drives the
// left I2S slot.
constexpr int8_t MIC_PIN_SCK = 5;
constexpr int8_t MIC_PIN_WS = 4;
constexpr int8_t MIC_PIN_SD = 6;

constexpr uint32_t MIC_SAMPLE_RATE_HZ = 16000;
constexpr uint32_t MIC_MAX_RECORD_SECONDS = 30;  // server limit: 960,000 bytes

struct AudioStats {
  size_t samples;
  uint32_t durationMs;
  size_t bytes;
  float rms;
  uint16_t peak;
  float rmsDbfs;
};

bool micBegin();
bool micReady();

// Digital gain is applied as a right shift of the 32-bit I2S frame: a smaller
// shift means more gain (each step is about 6 dB).
int micShift();
void micSetShift(int shift);

// Reads up to maxSamples 16 kHz mono signed 16-bit samples. Blocks until they
// arrive. Returns the number of samples written to out (0 on an I2S error).
size_t micRead(int16_t* out, size_t maxSamples);

// Records `seconds` of audio into a new PSRAM buffer. The caller must free()
// the returned buffer. Returns nullptr on failure.
int16_t* micRecord(uint32_t seconds, size_t* sampleCount);

// Reads `durationMs` of audio and returns its stats without keeping the audio.
AudioStats micMeasure(uint32_t durationMs);

AudioStats computeAudioStats(const int16_t* samples, size_t count);
void printAudioStats(const char* label, const AudioStats& stats);
