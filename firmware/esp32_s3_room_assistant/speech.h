#pragma once

#include <Arduino.h>

// On-board speech recognition (Espressif ESP-SR, runs without internet):
// the "Alexa" wake word (WakeNet9) and a few fixed light commands (MultiNet7).
//
// ESP-SR reads the microphone in its own tasks. Every block it reads is also
// copied into a 2-second buffer, which hands-free listening (listen.cpp)
// reads instead of the microphone, so both see the same audio.
//
// Needs the speech models in the "model" flash partition: partition scheme
// "ESP SR 16M" and firmware/srmodels/srmodels.bin flashed at 0xC10000 (see
// firmware/tools/build_srmodels.py). Without them speechBegin() returns false
// and the firmware falls back to reading the microphone directly.

enum class SpeechCommand { None, LightOn, LightOff, Sleep };

// Starts recognition in wake word mode. Call after micBegin().
bool speechBegin();
bool speechReady();

// True once after the wake word was heard (the flag is cleared).
bool speechTakeWake();
// True if the wake word was heard and not yet taken (leaves the flag set).
bool speechWakePending();

// Offline commands. While set (the server is unreachable), hearing the wake
// word switches straight to listening for a light command for about 6 s, in
// the recognizer's own task, so "Alexa, turn on the light" in one breath
// keeps the start of the command. speechTakeCommand returns the command once;
// *timedOut is set once when the window ended without one. Afterwards call
// speechListenForWakeWord().
void speechSetCommandsOnWake(bool enabled);
void speechListenForWakeWord();
SpeechCommand speechTakeCommand(bool* timedOut);

// Stops ESP-SR reading the microphone (for diagnostics that read it
// directly) and starts it again.
void speechPause();
void speechResume();

// The copy of the microphone audio for listen.cpp. speechReadAudio waits up to
// timeoutMs for samples; speechFlushAudio drops what is buffered.
size_t speechReadAudio(int16_t* out, size_t maxSamples, uint32_t timeoutMs);
void speechFlushAudio();
