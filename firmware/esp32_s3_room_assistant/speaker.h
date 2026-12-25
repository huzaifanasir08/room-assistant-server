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

enum class PlayResult { Done, Stopped, Failed };

// Returns true when playback should stop early (checked about every 30 ms).
using StopCheck = bool (*)();

// Plays mono signed 16-bit samples at the given rate. Blocks until done, or
// until `shouldStop` returns true.
PlayResult speakerPlay(const int16_t* samples, size_t count, uint32_t sampleRateHz,
                       StopCheck shouldStop = nullptr);

// Streamed playback, for audio that arrives over the network: begin, write
// blocks as they come (each write blocks until the amplifier has room, which
// paces the caller), end. A null `samples` writes `count` samples of silence.
bool speakerStreamBegin(uint32_t sampleRateHz);
bool speakerStreamWrite(const int16_t* samples, size_t count);
void speakerStreamEnd();

// Plays a sine tone, to check the speaker wiring without the server.
bool speakerBeep(uint32_t frequencyHz, uint32_t durationMs);
