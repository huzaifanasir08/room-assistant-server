// Adapted from the Arduino-ESP32 core's libraries/ESP_SR/src/esp32-hal-sr.c
// (SPDX-FileCopyrightText: 2015-2022 Espressif Systems (Shanghai) CO LTD,
// SPDX-License-Identifier: Unlicense OR CC0-1.0). See sr_engine.h for what
// changed.

#include "sr_engine.h"

#include "sdkconfig.h"

#if CONFIG_IDF_TARGET_ESP32S3 && (CONFIG_MODEL_IN_FLASH || CONFIG_MODEL_IN_SDCARD) && \
    !defined(CONFIG_SR_MN_EN_NONE)

#include <string.h>

#include "esp32-hal-log.h"
#include "esp_afe_sr_iface.h"
#include "esp_afe_sr_models.h"
#include "esp_heap_caps.h"
#include "esp_mn_iface.h"
#include "esp_mn_models.h"
#include "esp_mn_speech_commands.h"
#include "esp_vad.h"
#include "esp_wn_iface.h"
#include "flite_g2p.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "model_path.h"

// Command window length; MultiNet reports a timeout after it.
#define COMMAND_WINDOW_MS 5760

static const esp_afe_sr_iface_t *afe_handle = NULL;
static esp_afe_sr_data_t *afe_data = NULL;
static const esp_mn_iface_t *multinet = NULL;
static model_iface_data_t *mn_data = NULL;
static sr_engine_fill_cb fill_cb = NULL;
static sr_engine_event_cb event_cb = NULL;

// Written by the caller, read by the detect task.
static volatile sr_commands_mode_t requested_mode = SR_COMMANDS_OFF;
static volatile bool paused = false;
static volatile float requested_command_threshold = -1.0f;
static volatile bool feed_idle = true;

static void emit(sr_engine_event_t event, int command_id, float probability) {
  if (event_cb != NULL) {
    event_cb(event, command_id, probability);
  }
}

static void feed_task(void *arg) {
  (void)arg;
  const int chunk = afe_handle->get_feed_chunksize(afe_data);
  const int channels = afe_handle->get_feed_channel_num(afe_data);
  int16_t *buffer = heap_caps_malloc(chunk * channels * sizeof(int16_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  if (buffer == NULL) {
    esp_system_abort("No memory for the speech audio buffer");
  }
  memset(buffer, 0, chunk * channels * sizeof(int16_t));

  while (true) {
    if (paused) {
      feed_idle = true;
      vTaskDelay(pdMS_TO_TICKS(10));
      continue;
    }
    feed_idle = false;
    size_t bytes_read = 0;
    if (fill_cb(buffer, chunk * sizeof(int16_t), &bytes_read) != ESP_OK) {
      vTaskDelay(pdMS_TO_TICKS(100));
      continue;
    }
    // Mono microphone: spread it to the extra feed channels, if any (zeros).
    for (int i = chunk - 1; i >= 0 && channels > 1; i--) {
      const int16_t sample = buffer[i];
      for (int c = channels - 1; c >= 0; c--) {
        buffer[i * channels + c] = c == 0 ? sample : 0;
      }
    }
    afe_handle->feed(afe_data, buffer);
    vTaskDelay(2);
  }
}

// MultiNet recognizes a command best in a fresh window that starts just
// before it (measured: 20 of 24 test commands right after the wake word, 3 of
// 24 with one window left running). So each window starts at the wake word,
// or, in Continuous mode, when the AFE's voice detection hears speech begin
// (fed the audio just before that first), and ends with a command, a
// timeout, or, for a speech-started window, this much silence after the
// speech (measured: 8 of 24 with a 1 s end and 0.5 s preroll, 7 of 24 with
// no silence end and 0.75 s preroll).
#define WINDOW_END_SILENCE_MS 1000

static volatile sr_engine_stats_t stats;

// The last PREROLL_CHUNKS fetched chunks (about 0.5 s). Voice detection
// reports speech about a quarter second after it began; a window opened then
// is first fed this audio, so it starts in the quiet before the command.
#define PREROLL_CHUNKS 16
static int16_t *preroll = NULL;
static int preroll_next = 0;
static int preroll_count = 0;

static void remember_chunk(const int16_t *chunk, int chunk_samples) {
  memcpy(preroll + preroll_next * chunk_samples, chunk, chunk_samples * sizeof(int16_t));
  preroll_next = (preroll_next + 1) % PREROLL_CHUNKS;
  if (preroll_count < PREROLL_CHUNKS) {
    preroll_count++;
  }
}

// Opens a window; with_preroll replays the remembered audio into it, oldest
// first (the current chunk is the newest and is detected by the caller).
static void start_window(bool with_preroll, int chunk_samples) {
  multinet->clean(mn_data);
  if (!with_preroll) {
    return;
  }
  stats.last_cache_samples = (preroll_count - 1) * chunk_samples;
  for (int i = preroll_count - 1; i >= 1; i--) {
    const int index = (preroll_next - 1 - i + PREROLL_CHUNKS) % PREROLL_CHUNKS;
    multinet->detect(mn_data, preroll + index * chunk_samples);
  }
}

static void detect_task(void *arg) {
  (void)arg;
  const int chunk_samples = afe_handle->get_fetch_chunksize(afe_data);
  const int chunk_ms = chunk_samples * 1000 / 16000;
  sr_commands_mode_t mode = SR_COMMANDS_OFF;
  bool listening = false;  // a command window is open
  bool from_wake = false;  // ... opened by the wake word (ends by timeout only)
  int silent_ms = 0;
  preroll = heap_caps_malloc(PREROLL_CHUNKS * chunk_samples * sizeof(int16_t), MALLOC_CAP_SPIRAM);

  while (true) {
    if (paused) {
      vTaskDelay(pdMS_TO_TICKS(10));
      continue;
    }

    const float threshold = requested_command_threshold;
    if (threshold >= 0.0f) {
      requested_command_threshold = -1.0f;
      multinet->set_det_threshold(mn_data, threshold);
    }

    const sr_commands_mode_t wanted = requested_mode;
    if (wanted != mode) {
      // A window opened by the wake word stays open into Continuous (the
      // board switches mode as it wakes, while the command is spoken).
      if (!(wanted == SR_COMMANDS_CONTINUOUS && listening)) {
        listening = false;
      }
      mode = wanted;
    }

    afe_fetch_result_t *res = afe_handle->fetch(afe_data);
    if (res == NULL || res->ret_value == ESP_FAIL) {
      vTaskDelay(pdMS_TO_TICKS(10));
      continue;
    }

    if (preroll != NULL) {
      remember_chunk(res->data, chunk_samples);
    }

    if (res->wakeup_state == WAKENET_DETECTED) {
      emit(SR_ENGINE_EVENT_WAKE, -1, 0.0f);
      if (mode != SR_COMMANDS_OFF) {
        start_window(false, chunk_samples);  // the command starts after the wake word
        listening = true;
        from_wake = true;
        silent_ms = 0;
      }
      continue;
    }

    const bool speech = res->vad_state == VAD_SPEECH;
    if (!listening) {
      if (mode != SR_COMMANDS_CONTINUOUS || !speech) {
        continue;
      }
      start_window(preroll != NULL, chunk_samples);
      stats.speech_windows++;
      listening = true;
      from_wake = false;
      silent_ms = 0;
    }

    const esp_mn_state_t state = multinet->detect(mn_data, res->data);
    if (state == ESP_MN_STATE_DETECTED) {
      const esp_mn_results_t *result = multinet->get_results(mn_data);
      if (result->num > 0) {
        log_d("command %d (%s), probability %.2f", result->command_id[0], result->string, result->prob[0]);
        emit(SR_ENGINE_EVENT_COMMAND, result->command_id[0], result->prob[0]);
      }
      stats.detections++;
      listening = false;
    } else if (state == ESP_MN_STATE_TIMEOUT) {
      stats.timeouts++;
      listening = false;
      if (from_wake && mode != SR_COMMANDS_CONTINUOUS) {
        emit(SR_ENGINE_EVENT_TIMEOUT, -1, 0.0f);
      }
    } else if (!from_wake && WINDOW_END_SILENCE_MS > 0) {
      silent_ms = speech ? 0 : silent_ms + chunk_ms;
      if (silent_ms >= WINDOW_END_SILENCE_MS) {
        stats.silence_ends++;
        listening = false;
      }
    }
  }
}

esp_err_t sr_engine_start(sr_engine_fill_cb fill, const sr_engine_phrase_t *phrases,
                          size_t phrase_count, sr_engine_event_cb on_event) {
  if (afe_data != NULL) {
    return ESP_ERR_INVALID_STATE;
  }
  srmodel_list_t *models = esp_srmodel_init("model");
  if (models == NULL || models->num == 0) {
    return ESP_ERR_NOT_FOUND;
  }

  afe_config_t *config = afe_config_init("M", models, AFE_TYPE_SR, AFE_MODE_LOW_COST);
  if (config == NULL || config->wakenet_model_name == NULL) {
    afe_config_free(config);
    return ESP_ERR_NOT_FOUND;
  }
  afe_handle = esp_afe_handle_from_config(config);
  afe_data = afe_handle->create_from_config(config);
  afe_config_free(config);
  if (afe_data == NULL) {
    return ESP_ERR_NO_MEM;
  }

  char *mn_name = esp_srmodel_filter(models, ESP_MN_PREFIX, ESP_MN_ENGLISH);
  if (mn_name == NULL) {
    return ESP_ERR_NOT_FOUND;
  }
  multinet = esp_mn_handle_from_name(mn_name);
  mn_data = multinet->create(mn_name, COMMAND_WINDOW_MS);
  if (mn_data == NULL) {
    return ESP_ERR_NO_MEM;
  }
  if (afe_handle->get_fetch_chunksize(afe_data) != multinet->get_samp_chunksize(mn_data)) {
    return ESP_ERR_INVALID_SIZE;
  }

  esp_mn_commands_alloc(multinet, mn_data);
  for (size_t i = 0; i < phrase_count; i++) {
    char *phonemes = flite_g2p(phrases[i].text, 1);
    if (phonemes == NULL) {
      log_e("no phonemes for '%s'", phrases[i].text);
      stats.phrases_rejected++;
      continue;
    }
    esp_mn_commands_phoneme_add(phrases[i].command_id, phrases[i].text, phonemes);
    free(phonemes);
  }
  esp_mn_error_t *errors = esp_mn_commands_update();
  if (errors != NULL) {
    for (int i = 0; i < errors->num; i++) {
      log_e("command %d was not accepted", errors->phrases[i]->command_id);
    }
    stats.phrases_rejected += errors->num;
  }

  fill_cb = fill;
  event_cb = on_event;
  if (xTaskCreatePinnedToCore(feed_task, "SR feed", 4 * 1024, NULL, 5, NULL, 0) != pdPASS ||
      xTaskCreatePinnedToCore(detect_task, "SR detect", 8 * 1024, NULL, 5, NULL, 1) != pdPASS) {
    return ESP_ERR_NO_MEM;
  }
  return ESP_OK;
}

void sr_engine_set_commands(sr_commands_mode_t mode) {
  requested_mode = mode;
}

bool sr_engine_set_wake_threshold(float threshold) {
  if (afe_data == NULL) {
    return false;
  }
  if (threshold <= 0.0f) {
    return afe_handle->reset_wakenet_threshold(afe_data, 1) == 1;
  }
  return afe_handle->set_wakenet_threshold(afe_data, 1, threshold) == 1;
}

void sr_engine_set_command_threshold(float threshold) {
  requested_command_threshold = threshold;
}

sr_engine_stats_t sr_engine_stats(void) {
  sr_engine_stats_t copy = {stats.speech_windows, stats.silence_ends, stats.timeouts,
                            stats.detections, stats.last_cache_samples, stats.phrases_rejected};
  return copy;
}

void sr_engine_pause(void) {
  paused = true;
  // Let the feed task finish the block it is reading.
  for (int i = 0; i < 20 && !feed_idle; i++) {
    vTaskDelay(pdMS_TO_TICKS(10));
  }
}

void sr_engine_resume(void) {
  paused = false;
}

#else  // no speech models configured in this core

esp_err_t sr_engine_start(sr_engine_fill_cb fill, const sr_engine_phrase_t *phrases,
                          size_t phrase_count, sr_engine_event_cb on_event) {
  (void)fill;
  (void)phrases;
  (void)phrase_count;
  (void)on_event;
  return ESP_ERR_NOT_SUPPORTED;
}
void sr_engine_set_commands(sr_commands_mode_t mode) { (void)mode; }
bool sr_engine_set_wake_threshold(float threshold) {
  (void)threshold;
  return false;
}
void sr_engine_set_command_threshold(float threshold) { (void)threshold; }
sr_engine_stats_t sr_engine_stats(void) {
  sr_engine_stats_t empty = {0, 0, 0, 0, 0, 0};
  return empty;
}
void sr_engine_pause(void) {}
void sr_engine_resume(void) {}

#endif
