#include "speech.h"

#include <atomic>
#include <freertos/FreeRTOS.h>
#include <freertos/stream_buffer.h>

#include "mic.h"
#include "sr_engine.h"

namespace {

constexpr size_t TAP_BYTES = MIC_SAMPLE_RATE_HZ * 2 * sizeof(int16_t);  // 2 s
// Below the model's own (about 0.64), which missed most "Hi Alexa" and "Hey
// Alexa". Tested with 30 Piper clips in 10 voices (2026-12-25):
//   default: Alexa 6/10, Hi Alexa 3/10, Hey Alexa 1/10, 0 of 24 sentences woke it
//   0.55:    Alexa 10/10, Hi Alexa 6/10, Hey Alexa 7/10, 2 of 24 ("electric",
//            "a lexicon") woke it; the server's check then puts it back to sleep.
constexpr float DEFAULT_WAKE_THRESHOLD = 0.55f;

enum CommandId {
  CMD_LIGHT_ON,
  CMD_LIGHT_OFF,
  CMD_SLEEP,
  CMD_LIGHT_ON_BARE,
  CMD_LIGHT_OFF_BARE,
};

// MultiNet matches these phrases only. Bare forms ("light on") also cover a
// command whose first words were spoken during the wake word.
const sr_engine_phrase_t PHRASES[] = {
    {CMD_LIGHT_ON, "turn on the light"},       {CMD_LIGHT_ON, "switch on the light"},
    {CMD_LIGHT_ON, "turn the light on"},       {CMD_LIGHT_OFF, "turn off the light"},
    {CMD_LIGHT_OFF, "switch off the light"},   {CMD_LIGHT_OFF, "turn the light off"},
    {CMD_SLEEP, "go to sleep"},                {CMD_LIGHT_ON_BARE, "lights on"},
    {CMD_LIGHT_ON_BARE, "light on"},           {CMD_LIGHT_OFF_BARE, "lights off"},
    {CMD_LIGHT_OFF_BARE, "light off"},
};

bool running = false;
bool paused = false;
CommandListening listeningMode = CommandListening::Off;
float wakeThreshold = DEFAULT_WAKE_THRESHOLD;

std::atomic<bool> wakeHeard{false};
std::atomic<bool> commandTimedOut{false};
portMUX_TYPE commandLock = portMUX_INITIALIZER_UNLOCKED;
bool commandPending = false;
HeardCommand lastCommand;

StreamBufferHandle_t tap = nullptr;
StaticStreamBuffer_t tapControl;
uint8_t* tapStorage = nullptr;

// Called by ESP-SR's feed task for each block of 16 kHz mono audio.
esp_err_t fillAudio(void* out, size_t len, size_t* bytesRead) {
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

HeardCommand toHeardCommand(int commandId, float probability) {
  HeardCommand heard;
  heard.probability = probability;
  heard.heardAt = millis();
  switch (commandId) {
    case CMD_LIGHT_ON_BARE:
      heard.bare = true;
      [[fallthrough]];
    case CMD_LIGHT_ON:
      heard.command = SpeechCommand::LightOn;
      break;
    case CMD_LIGHT_OFF_BARE:
      heard.bare = true;
      [[fallthrough]];
    case CMD_LIGHT_OFF:
      heard.command = SpeechCommand::LightOff;
      break;
    case CMD_SLEEP:
      heard.command = SpeechCommand::Sleep;
      break;
    default:
      break;
  }
  return heard;
}

// Called by the recognizer's task; the main loop acts on the flags.
void onSpeechEvent(sr_engine_event_t event, int commandId, float probability) {
  switch (event) {
    case SR_ENGINE_EVENT_WAKE:
      wakeHeard = true;
      break;
    case SR_ENGINE_EVENT_COMMAND: {
      const HeardCommand heard = toHeardCommand(commandId, probability);
      portENTER_CRITICAL(&commandLock);
      lastCommand = heard;
      commandPending = true;
      portEXIT_CRITICAL(&commandLock);
      break;
    }
    case SR_ENGINE_EVENT_TIMEOUT:
      commandTimedOut = true;
      break;
  }
}

sr_commands_mode_t toEngineMode(CommandListening mode) {
  switch (mode) {
    case CommandListening::AfterWake: return SR_COMMANDS_AFTER_WAKE;
    case CommandListening::Continuous: return SR_COMMANDS_CONTINUOUS;
    default: return SR_COMMANDS_OFF;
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

  const esp_err_t result =
      sr_engine_start(fillAudio, PHRASES, sizeof(PHRASES) / sizeof(PHRASES[0]), onSpeechEvent);
  if (result != ESP_OK) {
    // A failed start leaves the models loaded but no tasks running; the
    // board then works without on-board speech until the next restart.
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
  if (wakeThreshold > 0.0f) {
    sr_engine_set_wake_threshold(wakeThreshold);
  }
  Serial.println("On-board speech ready: wake word \"Alexa\", light commands.");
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

void speechSetCommandListening(CommandListening mode) {
  if (!running || mode == listeningMode) {
    return;
  }
  listeningMode = mode;
  sr_engine_set_commands(toEngineMode(mode));
}

bool speechTakeCommand(HeardCommand* heard) {
  portENTER_CRITICAL(&commandLock);
  const bool pending = commandPending;
  commandPending = false;
  if (pending) {
    *heard = lastCommand;
  }
  portEXIT_CRITICAL(&commandLock);
  return pending;
}

bool speechTakeTimeout() {
  return commandTimedOut.exchange(false);
}

HeardCommand speechLastCommand() {
  portENTER_CRITICAL(&commandLock);
  const HeardCommand heard = lastCommand;
  portEXIT_CRITICAL(&commandLock);
  return heard;
}

const char* speechCommandName(SpeechCommand command) {
  switch (command) {
    case SpeechCommand::LightOn: return "light on";
    case SpeechCommand::LightOff: return "light off";
    case SpeechCommand::Sleep: return "go to sleep";
    default: return "none";
  }
}

bool speechSetWakeThreshold(float threshold) {
  if (!running || !sr_engine_set_wake_threshold(threshold)) {
    return false;
  }
  wakeThreshold = threshold;
  return true;
}

float speechWakeThreshold() {
  return wakeThreshold;
}

void speechSetCommandThreshold(float threshold) {
  if (running) {
    sr_engine_set_command_threshold(threshold);
  }
}

void speechPause() {
  if (running && !paused) {
    sr_engine_pause();
    paused = true;
  }
}

void speechResume() {
  if (running && paused) {
    paused = false;
    sr_engine_resume();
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
