#pragma once

// On-board speech recognition on Espressif ESP-SR 2.6.2: WakeNet (the wake
// word) and MultiNet (fixed command phrases).
//
// Adapted from the Arduino core's ESP_SR glue (esp32-hal-sr.c, Unlicense OR
// CC0-1.0). Unlike it, the wake word stays on while commands are listened for,
// so "Alexa" still works then, command results carry their probability, and
// the wake word threshold can be changed.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
  int command_id;
  const char *text;  // English phrase, e.g. "turn on the light"
} sr_engine_phrase_t;

// MultiNet reports a phrase as soon as it matches, which can be before the
// speaker has finished ("turn on the fan" in "turn on the fan and the
// socket"); the caller compares the time with the end of the utterance.
typedef enum {
  SR_ENGINE_EVENT_WAKE,     // the wake word was heard
  SR_ENGINE_EVENT_COMMAND,  // a phrase was recognized
  SR_ENGINE_EVENT_TIMEOUT,  // an after-wake command window ended without one
} sr_engine_event_t;

typedef enum {
  SR_COMMANDS_OFF,         // wake word only
  SR_COMMANDS_AFTER_WAKE,  // one command window (about 6 s) after each wake word
  SR_COMMANDS_CONTINUOUS,  // listen for commands all the time (and after a wake word)
} sr_commands_mode_t;

// Called from the recognizer's task: keep it short (set flags).
typedef void (*sr_engine_event_cb)(sr_engine_event_t event, int command_id, float probability);
// Fills `out` with `len` bytes of 16 kHz mono 16-bit audio.
typedef esp_err_t (*sr_engine_fill_cb)(void *out, size_t len, size_t *bytes_read);

esp_err_t sr_engine_start(sr_engine_fill_cb fill, const sr_engine_phrase_t *phrases,
                          size_t phrase_count, sr_engine_event_cb on_event);
void sr_engine_set_commands(sr_commands_mode_t mode);
// 0.4-0.9999; lower wakes more easily (and falsely more often). 0 restores the
// model's own threshold. Returns false if the value was refused.
bool sr_engine_set_wake_threshold(float threshold);
// MultiNet's detection threshold (0-1; lower accepts less certain matches).
void sr_engine_set_command_threshold(float threshold);
// Counters for diagnostics: windows opened by speech, ended by silence, by
// timeout, the audio replayed into the last window (in samples), and the
// phrases MultiNet refused at start (no phonemes, or not accepted).
typedef struct {
  uint32_t speech_windows, silence_ends, timeouts, detections, last_cache_samples;
  uint32_t phrases_rejected;
} sr_engine_stats_t;
sr_engine_stats_t sr_engine_stats(void);
// Stops and restarts reading the microphone and recognizing.
void sr_engine_pause(void);
void sr_engine_resume(void);

#ifdef __cplusplus
}
#endif
