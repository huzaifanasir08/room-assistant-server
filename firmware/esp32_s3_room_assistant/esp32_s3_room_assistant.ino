#include <Arduino.h>
#include <ArduinoJson.h>
#include <WiFi.h>
#include <esp_system.h>
#include <time.h>

#include "backend.h"
#include "listen.h"
#include "mic.h"
#include "prompts.h"
#include "relays.h"
#include "secrets.h"
#include "speaker.h"
#include "speech.h"
#include "status_led.h"
#include "voice_commands.h"

// Arduino IDE board settings: ESP32S3 Dev Module, Flash Size 16MB,
// PSRAM "OPI PSRAM", USB CDC On Boot "Enabled",
// Partition Scheme "ESP SR 16M (3MB APP/6MB SPIFFS/3.9MB MODEL)".
// The speech models are flashed once with the sketch; see README.

constexpr const char* FIRMWARE_VERSION = "0.9.0";

constexpr unsigned long WIFI_RETRY_MS = 30000;
constexpr unsigned long HTTP_RETRY_MS = 10000;
constexpr unsigned long HEARTBEAT_INTERVAL_MS = 30000;
constexpr time_t CLOCK_VALID_AFTER = 1704067200;  // 2024-01-01
constexpr uint32_t RECORD_SECONDS = 5;
constexpr uint32_t METER_INTERVAL_MS = 250;
// Awake mode ends after this long without a question.
constexpr unsigned long AWAKE_TIMEOUT_MS = 60000;
// The server remembers the conversation; the board starts a new one after
// this long without a question.
constexpr unsigned long CONVERSATION_MEMORY_MS = 5UL * 60UL * 1000UL;
// An utterance this short that ends right after the wake word was just
// "Alexa", so it is not sent.
constexpr unsigned long WAKE_ONLY_MAX_MS = 1500;
constexpr const char* WAKE_WORD_NAME = "Alexa";
// The on-board command window is about 6 s; this ends it if no timeout came.
constexpr unsigned long OFFLINE_COMMAND_MAX_MS = 9000;

// Declared before any function so the IDE's generated prototypes can use it.
enum class RecordAction { StatsOnly, Upload, DumpToSerial };

bool wifiStarted = false;
bool wifiWasConnected = false;
bool clockStarted = false;
bool clockReady = false;
bool testMessageSent = false;
bool testAttempted = false;
bool heartbeatAttempted = false;
bool meterEnabled = false;
// When on, every recording is also streamed over USB so tools/listen_monitor.py
// can save it as a WAV. Off by default: the binary data garbles a plain
// Serial Monitor.
bool sendRecordingsToPc = false;
unsigned long lastWifiAttempt = 0;
unsigned long lastTestAttempt = 0;
unsigned long lastHeartbeat = 0;
// Whether the last request reached the server (any HTTP answer). False until
// the first heartbeat, and whenever the internet or the server is down.
bool serverReachable = false;

// The ESP32 microphone listens from boot. Asleep, nothing is sent anywhere:
// the on-board recognizer waits for the wake word. Awake, every utterance is
// a question for the server until "go to sleep" or a minute of silence.
// Offline, the wake word starts the on-board light commands instead.
// 'a' turns the wake word off: then every utterance is answered.
bool wakeWordEnabled = true;
bool assistantAwake = false;
bool awaitingOfflineCommand = false;
unsigned long lastQuestionAt = 0;
unsigned long wakeHeardAt = 0;
unsigned long offlineCommandSince = 0;
String conversationId;
unsigned long conversationUsedAt = 0;

// HTTPS needs a valid clock to check the certificate; a LAN http:// server
// does not.
bool backendReady() {
  return WiFi.status() == WL_CONNECTED && (clockReady || !backendUsesTls());
}

bool serverOnline() {
  return backendReady() && serverReachable;
}

// Any HTTP answer means the server was reached; a negative code (no
// connection, DNS failure, timeout) means it was not.
void noteServerResult(int statusCode) {
  const bool reached = statusCode > 0;
  if (reached != serverReachable) {
    Serial.println(reached ? "Server reachable: questions are answered again."
                           : "Server unreachable: offline, only light commands work.");
  }
  serverReachable = reached;
}

int sendTestMessage() {
  JsonDocument document;
  document["device_id"] = DEVICE_ID;
  document["message"] = "Hello from ESP32";

  String payload;
  serializeJson(document, payload);
  return postJson("/api/v1/devices/test-message", payload);
}

int sendHeartbeat() {
  JsonDocument document;
  document["device_id"] = DEVICE_ID;
  document["firmware_version"] = FIRMWARE_VERSION;
  document["uptime_seconds"] = millis() / 1000;
  document["wifi_rssi"] = WiFi.RSSI();

  String payload;
  serializeJson(document, payload);
  return postJson("/api/v1/devices/heartbeat", payload);
}

// Never blocks for long: Wi-Fi reconnects in the background, the clock is set
// by SNTP in the background, and requests use short connect timeouts.
void maintainNetwork() {
  const unsigned long now = millis();
  if (WiFi.status() != WL_CONNECTED) {
    if (wifiWasConnected) {
      wifiWasConnected = false;
      Serial.println("Wi-Fi lost; reconnecting in the background.");
      noteServerResult(-1);
    }
    if (!wifiStarted || now - lastWifiAttempt >= WIFI_RETRY_MS) {
      if (!wifiStarted) {
        Serial.printf("Connecting to Wi-Fi: %s\n", WIFI_SSID);
      }
      WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
      wifiStarted = true;
      lastWifiAttempt = now;
    }
    return;
  }

  if (!wifiWasConnected) {
    wifiWasConnected = true;
    heartbeatAttempted = false;
    Serial.print("Wi-Fi connected. IP address: ");
    Serial.println(WiFi.localIP());
    if (!clockStarted) {
      clockStarted = true;
      configTime(0, 0, "pool.ntp.org", "time.cloudflare.com");
    }
  }
  if (!clockReady && time(nullptr) > CLOCK_VALID_AFTER) {
    clockReady = true;
    Serial.println("Clock synchronized.");
  }
  if (!backendReady()) {
    return;
  }

  if (!testMessageSent && (!testAttempted || now - lastTestAttempt >= HTTP_RETRY_MS)) {
    testAttempted = true;
    lastTestAttempt = now;
    const int statusCode = sendTestMessage();
    noteServerResult(statusCode);
    testMessageSent = statusCode == 200;
  }
  if (!heartbeatAttempted || millis() - lastHeartbeat >= HEARTBEAT_INTERVAL_MS) {
    heartbeatAttempted = true;
    lastHeartbeat = millis();
    noteServerResult(sendHeartbeat());
  }
}

void printHelp() {
  Serial.println("Commands:");
  Serial.println("  t  listening with the ESP32 mic on/off (on at boot)");
  Serial.println("  n  forget the conversation (the next question starts a new one)");
  Serial.printf("  a  wake word on/off (on: say \"%s\" first; off: every utterance is answered)\n",
                WAKE_WORD_NAME);
  Serial.println("  d  send each recording to the PC as audio (use tools/listen_monitor.py)");
  Serial.println("  b  speaker test beep");
  Serial.println("  c light <on|off|toggle>   c status   c polarity <low|high>");
  Serial.println("  k  contact test: is the wire on GPIO15 connected to GND? (find NO/NC)");
  Serial.println("  V<text>  treat text as recognized speech (e.g. Vturn on the light)");
  Serial.println("  P<path>  play a reply WAV from the server (sent by tools/voice_client.py --esp)");
  Serial.println("  S  stop the reply that is playing");
  Serial.println("  m  toggle level meter (RMS/peak every 250 ms)");
  Serial.println("  r  record 5 s and print stats (no upload)");
  Serial.println("  s  record 5 s, print stats, send to /api/v1/assistant/turn");
  Serial.println("  w  record 5 s and dump raw PCM over USB (for tools/capture_wav.py)");
  Serial.println("  x  print raw 32-bit I2S frames (wiring/timing check)");
  Serial.println("  p  swap the SCK/WS pins     l  switch left/right mic slot");
  Serial.println("  +  more mic gain    -  less mic gain");
  Serial.println("  h  this help");
}

void printListeningState() {
  if (!wakeWordEnabled) {
    Serial.println("Listening: every utterance is answered (wake word off).");
  } else if (assistantAwake) {
    Serial.println("Awake: ask anything. Say \"go to sleep\" when you are done.");
  } else {
    Serial.printf("Sleeping: say \"%s\" to wake me%s.\n", WAKE_WORD_NAME,
                  speechReady() ? " (heard on the board; nothing is sent until then)" : "");
  }
}

void wakeUp() {
  assistantAwake = true;
  lastQuestionAt = millis();
  ledSetMode(LedMode::Awake);
  printListeningState();
  // No flush here: the rest of "Alexa, what time is it?" is being recorded.
  speakerBeep(1000, 120);
}

void goToSleep(const char* reason) {
  assistantAwake = false;
  ledSetMode(LedMode::Asleep);
  Serial.printf("Going to sleep (%s).\n", reason);
  printListeningState();
  playPrompt(Prompt::Sleep);
  listenFlush();
}

void startListening() {
  meterEnabled = false;
  if (listenStart()) {
    assistantAwake = false;
    ledSetMode(LedMode::Asleep);
    printListeningState();
  }
}

// A recognized device command is executed locally instead of playing the
// language model's reply, which knows nothing about the relays.
void actOnReply(const TurnResult& result) {
  const VoiceCommandResult command = handleVoiceCommand(result.recognizedText);
  if (command == VoiceCommandResult::Executed) {
    ledFlashCommand();
  } else if (command == VoiceCommandResult::None && result.audioPath.length() > 0) {
    // The recognizer pauses for the download (HTTPS is slow while it runs)
    // and listens again during playback, so "Alexa" can interrupt the reply.
    speechPause();
    playReplyAudio(result.audioPath, stopRequested, speechResume);
    speechResume();
  }
}

// The conversation the next question continues ("" = a new one).
const String& currentConversation() {
  if (conversationId.length() > 0 && millis() - conversationUsedAt >= CONVERSATION_MEMORY_MS) {
    conversationId = "";
    Serial.println("Conversation forgotten (5 minutes without a question).");
  }
  return conversationId;
}

// Sends a question, continuing the conversation; starts a new one if the
// server has forgotten it.
int sendQuestion(const int16_t* pcm, size_t sampleCount, TurnResult* result, WakeWord wakeWord) {
  const size_t bytes = sampleCount * sizeof(int16_t);
  ledSetMode(LedMode::Thinking);
  speechPause();  // nothing to hear while waiting, and HTTPS is faster
  int statusCode = postAssistantTurn(pcm, bytes, result, wakeWord, currentConversation());
  if (statusCode == 404 && conversationId.length() > 0) {
    conversationId = "";
    statusCode = postAssistantTurn(pcm, bytes, result, wakeWord);
  }
  speechResume();
  ledSetMode(assistantAwake ? LedMode::Awake : LedMode::Asleep);
  noteServerResult(statusCode);
  if (statusCode == 200 && result->sessionId.length() > 0) {
    conversationId = result->sessionId;
    conversationUsedAt = millis();
  }
  return statusCode;
}

void sendTurnAndPlayReply(const int16_t* pcm, size_t sampleCount) {
  TurnResult result;
  if (sendQuestion(pcm, sampleCount, &result, WakeWord::Off) == 200) {
    actOnReply(result);
  }
}

// One utterance from hands-free listening, handled by the sleep/awake state.
// With the on-board wake word, only utterances after it get here; the
// server-side check (Required) is the fallback without the speech models.
void answerUtterance(const int16_t* pcm, size_t sampleCount) {
  WakeWord wakeWord = WakeWord::Off;
  if (wakeWordEnabled) {
    wakeWord = assistantAwake || speechReady() ? WakeWord::Optional : WakeWord::Required;
  }
  TurnResult result;
  const int statusCode = sendQuestion(pcm, sampleCount, &result, wakeWord);
  if (statusCode <= 0) {
    playPrompt(Prompt::ServerUnreachable);
    if (assistantAwake) {
      assistantAwake = false;  // say the wake word again for the offline commands
      ledSetMode(LedMode::Asleep);
      printListeningState();
    }
    return;
  }
  if (statusCode != 200 || result.status == "no_wake_word") {
    return;
  }
  if (result.status == "wake_word_only") {
    wakeUp();
    return;
  }
  if (wakeWordEnabled) {
    if (!assistantAwake) {
      wakeUp();  // "Alexa, <question>" in one breath
    }
    if (isSleepCommand(result.recognizedText)) {
      goToSleep("you asked");
      return;
    }
  }
  actOnReply(result);
  lastQuestionAt = millis();
}

String readCommandLine() {
  String line = Serial.readStringUntil('\n');
  line.trim();
  return line;
}

// The wake word, or an "S" waiting on the serial port (sent by the PC client),
// stops the reply that is playing so the user can ask something new.
bool stopRequested() {
  if (speechWakePending()) {
    return true;
  }
  if (Serial.available() > 0 && Serial.peek() == 'S') {
    Serial.read();
    return true;
  }
  return false;
}

// Plays a reply chosen by the PC (laptop-mic mode): "P/api/v1/assistant/turns/<id>/audio".
void playRequestedReply() {
  const String path = readCommandLine();
  if (!backendReady()) {
    Serial.println("Playback failed: waiting for Wi-Fi (and clock sync for HTTPS).");
    return;
  }
  playReplyAudio(path, stopRequested);
}

// Streams the PCM between text markers so a PC script can save it as a WAV.
void dumpPcmToSerial(const int16_t* pcm, size_t bytes) {
  Serial.printf("PCM_BEGIN %u %lu %d\n", static_cast<unsigned>(bytes),
                static_cast<unsigned long>(MIC_SAMPLE_RATE_HZ), micShift());
  Serial.flush();
  Serial.write(reinterpret_cast<const uint8_t*>(pcm), bytes);
  Serial.flush();
  Serial.println();
  Serial.println("PCM_END");
}

void recordAndReport(RecordAction action) {
  const bool upload = action == RecordAction::Upload;
  if (upload && !backendReady()) {
    Serial.println("Cannot upload yet: waiting for Wi-Fi (and clock sync for HTTPS).");
    return;
  }

  Serial.printf("Recording %lu s... speak now.\n",
                static_cast<unsigned long>(RECORD_SECONDS));
  size_t sampleCount = 0;
  int16_t* pcm = micRecord(RECORD_SECONDS, &sampleCount);
  if (pcm == nullptr) {
    return;
  }

  printAudioStats("Recorded:", computeAudioStats(pcm, sampleCount));
  if (upload) {
    if (sendRecordingsToPc) {
      dumpPcmToSerial(pcm, sampleCount * sizeof(int16_t));
    }
    sendTurnAndPlayReply(pcm, sampleCount);
  } else if (action == RecordAction::DumpToSerial) {
    dumpPcmToSerial(pcm, sampleCount * sizeof(int16_t));
  }
  free(pcm);
}

void handleUtterance(const int16_t* pcm, size_t sampleCount) {
  const unsigned long durationMs = sampleCount * 1000UL / MIC_SAMPLE_RATE_HZ;
  if (speechReady() && wakeWordEnabled) {
    if (awaitingOfflineCommand) {
      return;  // the on-board recognizer is handling it
    }
    if (!assistantAwake) {
      Serial.printf("Heard %.1f s of speech while asleep: not sent.\n", durationMs / 1000.0f);
      return;
    }
    if (durationMs < WAKE_ONLY_MAX_MS && millis() - wakeHeardAt < durationMs + 1000) {
      Serial.println("Listening for your question...");
      return;
    }
  }

  printAudioStats("Heard:", computeAudioStats(pcm, sampleCount));
  if (sendRecordingsToPc) {
    dumpPcmToSerial(pcm, sampleCount * sizeof(int16_t));
  }
  if (!serverOnline()) {
    Serial.println("Not sent: offline (no Wi-Fi, no clock for HTTPS, or the server is unreachable).");
    playPrompt(Prompt::Offline);
    listenFlush();
    return;
  }
  answerUtterance(pcm, sampleCount);
  listenFlush();  // drop the reply's own sound and the audio buffered meanwhile
  Serial.println("Listening...");
}

void onWakeWord() {
  wakeHeardAt = millis();
  if (!wakeWordEnabled) {
    return;
  }
  if (awaitingOfflineCommand || (!serverOnline() && !assistantAwake)) {
    // speech.cpp already switched to the light commands.
    if (!awaitingOfflineCommand) {
      offlineCommandSince = millis();
    }
    awaitingOfflineCommand = true;
    ledSetMode(LedMode::Awake);
    Serial.println("Wake word heard. Offline: say a light command (\"turn on the light\").");
    return;
  }
  Serial.println("Wake word heard.");
  if (assistantAwake) {
    lastQuestionAt = millis();  // also stops a reply that is playing
  } else {
    wakeUp();
  }
}

void finishOfflineCommand() {
  awaitingOfflineCommand = false;
  speechListenForWakeWord();
  ledSetMode(LedMode::Asleep);
  listenFlush();
}

void onOfflineCommand(SpeechCommand command) {
  switch (command) {
    case SpeechCommand::LightOn:
    case SpeechCommand::LightOff:
      Serial.println("Offline command heard on the board.");
      ledFlashCommand();
      switchLight(command == SpeechCommand::LightOn);
      break;
    case SpeechCommand::Sleep:
      Serial.println("Going to sleep (you asked).");
      playPrompt(Prompt::Sleep);
      break;
    default:
      break;
  }
  finishOfflineCommand();
}

void handleSpeechEvents() {
  if (!speechReady()) {
    return;
  }
  speechSetCommandsOnWake(wakeWordEnabled && !serverOnline() && !assistantAwake);
  if (speechTakeWake()) {
    onWakeWord();
  }
  bool timedOut = false;
  const SpeechCommand command = speechTakeCommand(&timedOut);
  if (command != SpeechCommand::None) {
    onOfflineCommand(command);
  } else if (awaitingOfflineCommand &&
             (timedOut || millis() - offlineCommandSince >= OFFLINE_COMMAND_MAX_MS)) {
    Serial.println("No light command heard. Offline, questions can't be answered.");
    playPrompt(Prompt::Offline);
    finishOfflineCommand();
  }
}

// Diagnostics that read the microphone directly stop the on-board recognizer
// meanwhile (both cannot read it at once).
void withMicrophone(void (*action)()) {
  speechPause();
  action();
  speechResume();
  listenFlush();
}

void changeGain(int shiftDelta) {
  micSetShift(micShift() + shiftDelta);
  Serial.printf("Mic shift now %d (lower = louder).\n", micShift());
}

void handleSerialCommands() {
  while (Serial.available() > 0) {
    const char command = static_cast<char>(Serial.read());
    switch (command) {
      case 'd':
        sendRecordingsToPc = !sendRecordingsToPc;
        Serial.printf("Sending recordings to the PC %s.\n", sendRecordingsToPc ? "on" : "off");
        break;
      case 't':
        if (listenActive()) {
          listenStop();
        } else {
          startListening();
        }
        break;
      case 'n':
        conversationId = "";
        Serial.println("Conversation forgotten.");
        break;
      case 'a':
        wakeWordEnabled = !wakeWordEnabled;
        assistantAwake = false;
        Serial.printf("Wake word %s.\n", wakeWordEnabled ? "on" : "off");
        printListeningState();
        break;
      case 'm':
        if (listenActive()) {
          listenStop();
        }
        meterEnabled = !meterEnabled;
        if (meterEnabled) {
          speechPause();
        } else {
          speechResume();
        }
        Serial.printf("Level meter %s.\n", meterEnabled ? "on" : "off");
        break;
      case 'r':
        withMicrophone([] { recordAndReport(RecordAction::StatsOnly); });
        break;
      case 's':
        withMicrophone([] { recordAndReport(RecordAction::Upload); });
        break;
      case 'w':
        withMicrophone([] { recordAndReport(RecordAction::DumpToSerial); });
        break;
      case 'x':
        withMicrophone([] { micPrintRawFrames(64); });
        break;
      case 'p':
        withMicrophone([] { micSwapClockPins(); });
        break;
      case 'l':
        withMicrophone([] { micToggleSlot(); });
        break;
      case '+':
        changeGain(-1);
        break;
      case '-':
        changeGain(+1);
        break;
      case 'b':
        Serial.println(speakerBeep(1000, 500) ? "Beep done." : "Beep failed.");
        break;
      case 'P':
        playRequestedReply();
        break;
      case 'S':
        Serial.println("Nothing playing.");
        break;
      case 'c':
        relayManualCommand(readCommandLine());
        break;
      case 'k':
        relayContactTest();
        break;
      case 'V':
        if (handleVoiceCommand(readCommandLine()) == VoiceCommandResult::Executed) {
          ledFlashCommand();
        }
        break;
      case 'h':
      case '?':
        printHelp();
        break;
      default:
        break;  // ignore newlines and unknown keys
    }
  }
}

const char* resetReasonText(esp_reset_reason_t reason) {
  switch (reason) {
    case ESP_RST_POWERON: return "power on";
    case ESP_RST_EXT: return "reset pin";
    case ESP_RST_SW: return "software restart";
    case ESP_RST_PANIC: return "CRASH (panic)";
    case ESP_RST_INT_WDT: return "CRASH (interrupt watchdog)";
    case ESP_RST_TASK_WDT: return "CRASH (task watchdog)";
    case ESP_RST_WDT: return "CRASH (watchdog)";
    case ESP_RST_DEEPSLEEP: return "wake from deep sleep";
    case ESP_RST_BROWNOUT: return "POWER DIP (brownout: supply voltage dropped too low)";
    case ESP_RST_USB: return "USB (reset by the PC)";
    default: return "unknown";
  }
}

void setup() {
  relaysBegin();  // first, so the relays are released as early as possible
  Serial.begin(115200);
  delay(500);
  Serial.printf("\nRoom Assistant ESP32-S3 firmware %s\n", FIRMWARE_VERSION);
  Serial.printf("Last restart: %s\n", resetReasonText(esp_reset_reason()));
  Serial.printf("PSRAM: %s (%u bytes free)\n", psramFound() ? "found" : "NOT FOUND",
                static_cast<unsigned>(ESP.getFreePsram()));

  relaysPrintPins();
  speakerBegin();

  WiFi.mode(WIFI_STA);
  WiFi.persistent(false);
  WiFi.setAutoReconnect(true);

  ledSetMode(LedMode::Asleep);
  printHelp();
  if (micBegin()) {
    speechBegin();
    startListening();
  }
}

void loop() {
  handleSerialCommands();
  handleSpeechEvents();
  ledUpdate(!serverOnline());

  // The meter and listening read audio continuously, which paces the loop, so
  // both skip the idle delay below (it would drop audio).
  const bool streamingAudio = meterEnabled || listenActive();
  if (meterEnabled && micReady()) {
    printAudioStats("Level:", micMeasure(METER_INTERVAL_MS));
  }

  if (listenActive()) {
    const int16_t* pcm = nullptr;
    size_t sampleCount = 0;
    if (listenPoll(&pcm, &sampleCount)) {
      handleUtterance(pcm, sampleCount);
    }
    // Network requests would stall the microphone mid-sentence.
    if (listenCapturing()) {
      return;
    }
    if (wakeWordEnabled && assistantAwake && millis() - lastQuestionAt >= AWAKE_TIMEOUT_MS) {
      goToSleep("no question for a minute");
    }
  }

  // Keep the offline command window responsive.
  if (!awaitingOfflineCommand) {
    maintainNetwork();
  }

  if (!streamingAudio) {
    delay(20);
  }
}
