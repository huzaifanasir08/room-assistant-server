#pragma once

#include <Arduino.h>

// MAX98357A amplifier wiring: BCLK->GPIO7, LRC->GPIO8, DIN->GPIO9, SD->GPIO10,
// VIN->5V. SD is held low (amplifier shut down) except while playing, so the
// speaker does not hiss or pop when idle.
constexpr int8_t AMP_PIN_BCLK = 7;
constexpr int8_t AMP_PIN_LRC = 8;
constexpr int8_t AMP_PIN_DIN = 9;
constexpr int8_t AMP_PIN_SD = 10;

void speakerBegin();  // also loads the saved volume

// Volume, 0-100 % of full scale; default 50. Saved in flash. Above 50 the
// amplifier should run from the phone charger's 5 V, not the ESP32's: the
// 4 ohm speaker can otherwise pull the supply down and reset the board.
constexpr uint8_t SPEAKER_DEFAULT_VOLUME = 50;
void speakerSetVolume(uint8_t percent);
uint8_t speakerVolume();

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
