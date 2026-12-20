#pragma once

#include <Arduino.h>

// MAX98357A amplifier wiring: BCLK->GPIO7, LRC->GPIO8, DIN->GPIO9, SD->GPIO10,
// VIN->5V. SD is held low (amplifier shut down) except while playing, so the
// speaker does not hiss or pop when idle.
constexpr int8_t AMP_PIN_BCLK = 7;
constexpr int8_t AMP_PIN_LRC = 8;
constexpr int8_t AMP_PIN_DIN = 9;
constexpr int8_t AMP_PIN_SD = 10;

void speakerBegin();

// Plays mono signed 16-bit samples at the given rate. Blocks until done.
bool speakerPlay(const int16_t* samples, size_t count, uint32_t sampleRateHz);

// Plays a sine tone, to check the speaker wiring without the server.
bool speakerBeep(uint32_t frequencyHz, uint32_t durationMs);
