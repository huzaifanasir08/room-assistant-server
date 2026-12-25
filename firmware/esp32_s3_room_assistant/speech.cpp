#include "speech.h"

#include <ESP_SR.h>
#include <atomic>
#include <esp32-hal-sr.h>
#include <freertos/FreeRTOS.h>
#include <freertos/stream_buffer.h>

#include "mic.h"

namespace {

constexpr size_t TAP_BYTES = MIC_SAMPLE_RATE_HZ * 2 * sizeof(int16_t);  // 2 s
constexpr uint32_t PAUSE_SETTLE_MS = 100;  // lets the feed task finish its block

enum CommandId { CMD_LIGHT_ON, CMD_LIGHT_OFF, CMD_SLEEP };

// MultiNet matches these phrases only; anything else times out. Bare forms
// ("light on") cover a command whose first words were spoken during the wake
// word.
const sr_cmd_t COMMANDS[] = {
    {CMD_LIGHT_ON, "turn on the light"},   {CMD_LIGHT_ON, "switch on the light"},
    {CMD_LIGHT_ON, "turn the light on"},   {CMD_LIGHT_ON, "lights on"},
    {CMD_LIGHT_ON, "light on"},            {CMD_LIGHT_OFF, "turn off the light"},
    {CMD_LIGHT_OFF, "switch off the light"}, {CMD_LIGHT_OFF, "turn the light off"},
    {CMD_LIGHT_OFF, "lights off"},         {CMD_LIGHT_OFF, "light off"},
    {CMD_SLEEP, "go to sleep"},
};

bool running = false;
bool paused = false;
std::atomic<bool> wakeHeard{false};
std::atomic<int> commandHeard{-1};
std::atomic<bool> commandTimedOut{false};
std::atomic<bool> commandsOnWake{false};

StreamBufferHandle_t tap = nullptr;
StaticStreamBuffer_t tapControl;
uint8_t* tapStorage = nullptr;

// Called by ESP-SR's feed task for each block of 16 kHz mono audio.
esp_err_t fillAudio(void*, void* out, size_t len, size_t* bytesRead, uint32_t) {
  int16_t* samples = static_cast<int16_t*>(out);
  const size_t wanted = len / sizeof(int16_t);
  size_t filled = 0;
  while (filled < wanted) {
    const size_t got = micRead(samples + filled, wanted - filled);
    if (got == 0) {
      *bytesRead = filled * sizeof(int16_t);
      return ESP_FAIL;
    }
    filled += got;
  }
  *bytesRead = len;
  // Never blocks: if listen.cpp is busy (uploading, playing), audio is
  // dropped; it flushes the buffer afterwards anyway.
  xStreamBufferSend(tap, out, len, 0);
  return ESP_OK;
}

// Called by ESP-SR's handler task; the main loop acts on the flags.
void onSpeechEvent(void*, sr_event_t event, int commandId, int) {
  switch (event) {
    case SR_EVENT_WAKEWORD:
      if (commandsOnWake) {
        commandHeard = -1;
        commandTimedOut = false;
        sr_set_mode(SR_MODE_COMMAND);
      }
      wakeHeard = true;
      break;
    case SR_EVENT_COMMAND:
      commandHeard = commandId;
      break;
    case SR_EVENT_TIMEOUT:
      commandTimedOut = true;
      break;
    default:
      break;
  }
}

}  // namespace

bool speechBegin() {
  if (running) {
    return true;
  }
  if (!micReady()) {
    return false;
  }
  tapStorage = static_cast<uint8_t*>(ps_malloc(TAP_BYTES + 1));
  if (tapStorage == nullptr) {
    Serial.println("On-board speech: no PSRAM for the audio buffer.");
    return false;
  }
  tap = xStreamBufferCreateStatic(TAP_BYTES, sizeof(int16_t), tapStorage, &tapControl);

  const esp_err_t result = sr_start(fillAudio, nullptr, SR_CHANNELS_MONO, SR_MODE_WAKEWORD, "M",
                                    COMMANDS, sizeof(COMMANDS) / sizeof(COMMANDS[0]),
                                    onSpeechEvent, nullptr);
  if (result != ESP_OK) {
    Serial.printf(
        "On-board speech did not start (%s): flash the speech models with partition scheme "
        "\"ESP SR 16M\" (see README). Using the server for the wake word instead.\n",
        esp_err_to_name(result));
    vStreamBufferDelete(tap);
    tap = nullptr;
    free(tapStorage);
    tapStorage = nullptr;
    return false;
  }
  running = true;
  Serial.println("On-board speech ready: wake word \"Alexa\", offline light commands.");
  return true;
}

bool speechReady() {
  return running;
}

bool speechTakeWake() {
  return wakeHeard.exchange(false);
}

bool speechWakePending() {
  return wakeHeard.load();
}

void speechSetCommandsOnWake(bool enabled) {
  commandsOnWake = enabled;
}

void speechListenForWakeWord() {
  if (running) {
    sr_set_mode(SR_MODE_WAKEWORD);
  }
}

SpeechCommand speechTakeCommand(bool* timedOut) {
  *timedOut = commandTimedOut.exchange(false);
  switch (commandHeard.exchange(-1)) {
    case CMD_LIGHT_ON: return SpeechCommand::LightOn;
    case CMD_LIGHT_OFF: return SpeechCommand::LightOff;
    case CMD_SLEEP: return SpeechCommand::Sleep;
    default: return SpeechCommand::None;
  }
}

void speechPause() {
  if (running && !paused) {
    sr_pause();
    paused = true;
    delay(PAUSE_SETTLE_MS);
  }
}

void speechResume() {
  if (running && paused) {
    paused = false;
    sr_resume();
  }
}

size_t speechReadAudio(int16_t* out, size_t maxSamples, uint32_t timeoutMs) {
  if (!running) {
    return 0;
  }
  return xStreamBufferReceive(tap, out, maxSamples * sizeof(int16_t), pdMS_TO_TICKS(timeoutMs)) /
         sizeof(int16_t);
}

void speechFlushAudio() {
  if (running) {
    xStreamBufferReset(tap);
  }
}
