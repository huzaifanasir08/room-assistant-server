#include "speech.h"

#include <atomic>
#include <freertos/FreeRTOS.h>
#include <freertos/stream_buffer.h>

#include "mic.h"
#include "relays.h"
#include "sr_engine.h"

namespace {

constexpr size_t TAP_BYTES = MIC_SAMPLE_RATE_HZ * 2 * sizeof(int16_t);  // 2 s
// Below the model's own (about 0.64), which missed most "Hi Alexa" and "Hey
// Alexa". Tested with 30 Piper clips in 10 voices (2026-12-25):
//   default: Alexa 6/10, Hi Alexa 3/10, Hey Alexa 1/10, 0 of 24 sentences woke it
//   0.55:    Alexa 10/10, Hi Alexa 6/10, Hey Alexa 7/10, 2 of 24 ("electric",
//            "a lexicon") woke it; the server's check then puts it back to sleep.
constexpr float DEFAULT_WAKE_THRESHOLD = 0.55f;

// A command id holds the action: relay mask * 2 + on, plus CMD_BARE for a
// bare phrase ("fan on"); "go to sleep" is CMD_SLEEP.
constexpr int CMD_BARE = 64;
constexpr int CMD_SLEEP = 200;

constexpr int commandId(uint8_t mask, bool on, bool bare) {
  return mask * 2 + (on ? 1 : 0) + (bare ? CMD_BARE : 0);
}

// What a phrase calls a target; "the" is added where English needs it.
struct Target {
  const char* name;
  uint8_t mask;
  bool article;  // "turn on the fan", but "turn on everything"
};
const Target TARGETS[] = {
    {"wall light", relayBit(RELAY_WALL), true},
    {"roof light", relayBit(RELAY_ROOF), true},
    {"fan", relayBit(RELAY_FAN), true},
    {"socket", relayBit(RELAY_SOCKET), true},
    {"light", RELAYS_LIGHTS, true},
    {"lights", RELAYS_LIGHTS, true},
    {"everything", RELAYS_ALL, false},
};
constexpr size_t MAX_PHRASES = 100;
constexpr size_t PHRASE_TEXT = 64;  // ESP-SR allows 63 characters
sr_engine_phrase_t* phrases = nullptr;
char (*phraseTexts)[PHRASE_TEXT] = nullptr;
size_t phraseCount = 0;

void addPhrase(int id, const char* format, const char* a, const char* b = "") {
  if (phraseCount >= MAX_PHRASES) {
    return;
  }
  snprintf(phraseTexts[phraseCount], PHRASE_TEXT, format, a, b);
  phrases[phraseCount] = {id, phraseTexts[phraseCount]};
  phraseCount++;
}

// MultiNet matches these phrases only (57). Online, the full ones run on the
// board and the bare ones go to the server; offline, all count. Combinations
// of two devices are left out: MultiNet reports "turn on the fan" before "and
// the socket" is said (0 of 12 pairs right in a test), and fragments such as
// "and the socket" were never recognized. Kept while the recognizer runs.
bool buildPhrases() {
  phrases = static_cast<sr_engine_phrase_t*>(ps_malloc(MAX_PHRASES * sizeof(sr_engine_phrase_t)));
  phraseTexts = static_cast<char (*)[PHRASE_TEXT]>(ps_malloc(MAX_PHRASES * PHRASE_TEXT));
  if (phrases == nullptr || phraseTexts == nullptr) {
    return false;
  }
  for (const bool on : {true, false}) {
    const char* state = on ? "on" : "off";
    for (const Target& t : TARGETS) {
      char target[32];
      snprintf(target, sizeof(target), "%s%s", t.article ? "the " : "", t.name);
      const int full = commandId(t.mask, on, false);
      addPhrase(full, on ? "turn on %s" : "turn off %s", target);
      addPhrase(full, on ? "switch on %s" : "switch off %s", target);
      addPhrase(full, "turn %s %s", target, state);
      addPhrase(commandId(t.mask, on, true), "%s %s", t.name, state);
    }
  }
  addPhrase(CMD_SLEEP, "%s%s", "go to sleep");
  return true;
}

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

HeardCommand toHeardCommand(int id, float probability) {
  HeardCommand heard;
  heard.probability = probability;
  heard.heardAt = millis();
  if (id == CMD_SLEEP) {
    heard.command = SpeechCommand::Sleep;
    return heard;
  }
  heard.bare = id >= CMD_BARE;
  const int action = id % CMD_BARE;
  const uint8_t mask = static_cast<uint8_t>(action / 2) & RELAYS_ALL;
  (action % 2 == 1 ? heard.onMask : heard.offMask) = mask;
  if (mask != 0) {
    heard.command = SpeechCommand::Switch;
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
      if (heard.command == SpeechCommand::None) {
        break;
      }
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

  if (!buildPhrases()) {
    Serial.println("On-board speech: no PSRAM for the command phrases.");
    return false;
  }
  const esp_err_t result = sr_engine_start(fillAudio, phrases, phraseCount, onSpeechEvent);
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
  const uint32_t rejected = sr_engine_stats().phrases_rejected;
  Serial.printf("On-board speech ready: wake word \"Alexa\", %u command phrases", static_cast<unsigned>(phraseCount));
  if (rejected > 0) {
    Serial.printf(" (%lu NOT accepted by the recognizer)", (unsigned long)rejected);
  }
  Serial.println(".");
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

namespace {

void appendDevices(String* name, uint8_t mask, const char* state) {
  if (mask == 0) {
    return;
  }
  if (name->length() > 0) {
    *name += ", ";
  }
  if (mask == RELAYS_ALL) {
    *name += "everything";
  } else {
    bool first = true;
    for (size_t i = 0; i < RELAY_COUNT; ++i) {
      if (mask & relayBit(i)) {
        if (!first) {
          *name += " + ";
        }
        *name += RELAYS[i].name;
        first = false;
      }
    }
  }
  *name += ' ';
  *name += state;
}

}  // namespace

String speechCommandName(const HeardCommand& heard) {
  switch (heard.command) {
    case SpeechCommand::Sleep:
      return "go to sleep";
    case SpeechCommand::Switch:
      break;
    default:
      return "none";
  }
  String name;
  appendDevices(&name, heard.onMask, "on");
  appendDevices(&name, heard.offMask, "off");
  return name;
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
