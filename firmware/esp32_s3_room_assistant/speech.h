#pragma once

#include <Arduino.h>

// On-board speech recognition (Espressif ESP-SR, runs without internet):
// the "Alexa" wake word (WakeNet9) and fixed commands for the four relays
// (MultiNet7), through sr_engine.c.
//
// ESP-SR reads the microphone in its own tasks. Every block it reads is also
// copied into a 2-second buffer, which hands-free listening (listen.cpp)
// reads instead of the microphone, so both see the same audio.
//
// Needs the speech models in the "model" flash partition: partition scheme
// "ESP SR 16M" and firmware/srmodels/srmodels.bin flashed at 0xC10000 (see
// firmware/tools/build_srmodels.py). Without them speechBegin() returns false
// and the firmware falls back to reading the microphone directly.

enum class SpeechCommand { None, Switch, Sleep };

struct HeardCommand {
  SpeechCommand command = SpeechCommand::None;
  uint8_t onMask = 0;   // Switch: relays to switch on (relays.h bits)
  uint8_t offMask = 0;  // Switch: relays to switch off
  // A bare phrase ("fan on", "lights off") rather than a full one ("turn on
  // the fan"). Bare phrases also match questions such as "is the fan on", so
  // online they are left to the server.
  bool bare = false;
  float probability = 0.0f;
  unsigned long heardAt = 0;  // millis()
};

// Starts recognition (wake word only). Call after micBegin().
bool speechBegin();
bool speechReady();

// True once after the wake word was heard (the flag is cleared).
bool speechTakeWake();
// True if the wake word was heard and not yet taken (leaves the flag set).
bool speechWakePending();

// When the command phrases are listened for. AfterWake: one window of about
// 6 s after each wake word (speechTakeTimeout reports its end without a
// command). Continuous: all the time, wake word included. The wake word is
// always listened for.
enum class CommandListening { Off, AfterWake, Continuous };
void speechSetCommandListening(CommandListening mode);
// True once per recognized command; fills *heard.
bool speechTakeCommand(HeardCommand* heard);
bool speechTakeTimeout();
// The last command heard, for diagnostics.
HeardCommand speechLastCommand();
// "fan on", "wall + roof off", "everything on", "go to sleep", "none".
String speechCommandName(const HeardCommand& heard);

// Wake word sensitivity: 0.4-0.9999, lower wakes more easily (also falsely).
// 0 = the model's own threshold. Returns false if refused.
bool speechSetWakeThreshold(float threshold);
float speechWakeThreshold();

// Command recognition threshold (0-1, lower accepts less certain matches).
void speechSetCommandThreshold(float threshold);

// Stops ESP-SR reading the microphone (for diagnostics that read it
// directly, and uploads) and starts it again.
void speechPause();
void speechResume();

// The copy of the microphone audio for listen.cpp. speechReadAudio waits up to
// timeoutMs for samples; speechFlushAudio drops what is buffered.
size_t speechReadAudio(int16_t* out, size_t maxSamples, uint32_t timeoutMs);
void speechFlushAudio();
