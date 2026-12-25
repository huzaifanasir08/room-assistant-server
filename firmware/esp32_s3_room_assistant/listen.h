#pragma once

#include <Arduino.h>

// Hands-free listening: measures the room's noise floor, waits for speech
// louder than it, records until the speaker pauses, then hands back the
// utterance so the caller can upload it.

bool listenStart();
void listenStop();

// Drops buffered audio and any utterance being recorded. Call after playing
// sound or a long network request, so the speaker's own voice or stale audio
// is not taken for speech.
void listenFlush();
bool listenActive();

// True while an utterance is being captured (callers should avoid slow work
// such as HTTP requests then, or audio will be lost).
bool listenCapturing();

// Processes one 32 ms block of audio. Returns true when a complete utterance is
// ready; *pcm then points to it (owned by this module, valid until the next
// call) and *sampleCount holds its length.
bool listenPoll(const int16_t** pcm, size_t* sampleCount);
