#include <Arduino.h>
#include <ArduinoJson.h>
#include <WiFi.h>
#include <esp_system.h>
#include <time.h>

#include "backend.h"
#include "listen.h"
#include "mic.h"
#include "panel_sync.h"
#include "prompts.h"
#include "relays.h"
#include "secrets.h"
#include "speaker.h"
#include "speech.h"
#include "sr_engine.h"
#include "status_led.h"
#include "voice_commands.h"

#include <atomic>

// What the board does with a command it recognized (takeBoardCommand). Declared
// here, before the prototypes the Arduino build adds.
enum class BoardDecision {
  None,       // no command heard during the utterance
  Run,        // carry it out on the board
  AskServer,  // online: send the utterance to the server instead
};

// Arduino IDE board settings: ESP32S3 Dev Module, Flash Size 16MB,
// PSRAM "OPI PSRAM", USB CDC On Boot "Enabled",
// Partition Scheme "ESP SR 16M (3MB APP/6MB SPIFFS/3.9MB MODEL)".
// The speech models are flashed once with the sketch; see README.

constexpr const char* FIRMWARE_VERSION = "0.12.0";

constexpr unsigned long WIFI_RETRY_MS = 30000;
constexpr unsigned long HTTP_RETRY_MS = 10000;
// The board reports its state and picks up the web panel's commands every
// PANEL_SYNC_INTERVAL_MS (panel_sync.h); an older server without the sync
// route gets a heartbeat this often instead.
constexpr unsigned long HEARTBEAT_INTERVAL_MS = 30000;
// A dropped connection (after a reply was interrupted) is reopened this soon,
// in the background, so the next question does not wait for the handshake.
constexpr unsigned long RECONNECT_AFTER_MS = 2000;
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
// A wake word that fired at least this long after a recording started was
// said inside it.
constexpr unsigned long WAKE_INSIDE_MARGIN_MS = 400;
// The on-board command window is about 6 s; this ends it if no timeout came.
constexpr unsigned long OFFLINE_COMMAND_MAX_MS = 9000;
// Online, a device command recognized on the board is carried out there (no
// upload) if it was a full phrase ("turn on the fan"), at least this
// probable, and the utterance was no longer than a command (the longest,
// "Alexa, turn off the wall light and the socket", takes about 4 s).
constexpr float LOCAL_COMMAND_MIN_PROBABILITY = 0.0f;
constexpr unsigned long LOCAL_COMMAND_MAX_MS = 4500;
// An utterance ends after 800 ms of quiet, so online a command heard longer
// than this before the end was followed by more words and goes to the server.
// This catches only some: the recognizer often reports "turn on the fan" in
// "turn on the fan and the socket" late (measured 0.4-1 s before the end, a
// lone command -0.1-0.4 s), which is why the server also checks every board
// command (CommandCheck below).
constexpr unsigned long COMMAND_TAIL_MAX_MS = 1000;
// How long the end of an utterance waits for the board's command result.
constexpr unsigned long COMMAND_RESULT_WAIT_MS = 400;
// A command heard without an utterance (too quiet for listening) is carried
// out after this long.
constexpr unsigned long LONE_COMMAND_DELAY_MS = 1500;

// Declared before any function so the IDE's generated prototypes can use it.
enum class RecordAction { StatsOnly, Upload, DumpToSerial };

bool wifiStarted = false;
bool wifiWasConnected = false;
bool clockStarted = false;
volatile bool clockReady = false;  // also read by networkTask
bool testMessageSent = false;
bool testAttempted = false;
volatile bool heartbeatAttempted = false;  // reset here, used by networkTask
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
volatile bool serverReachable = false;  // set by both tasks

// The ESP32 microphone listens from boot. Asleep, nothing is sent anywhere:
// the on-board recognizer waits for the wake word. Awake, every utterance is
// a question for the server until "go to sleep" or a minute of silence.
// Offline, the wake word starts the on-board device commands instead.
// 'a' turns the wake word off: then every utterance is answered.
bool wakeWordEnabled = true;
bool assistantAwake = false;
bool awaitingOfflineCommand = false;
unsigned long lastQuestionAt = 0;
unsigned long wakeHeardAt = 0;
unsigned long offlineCommandSince = 0;
// A command heard on the board while online, waiting for the end of its
// utterance to decide between the board and the server.
HeardCommand pendingCommand;
bool commandPending = false;
// Set when the on-board wake word woke the board. The utterance it was heard
// in is sent with X-Wake-Word: required, so a false wake (a sentence that
// only sounded like "Alexa") is caught by the server and the board sleeps
// again.
bool verifyNextWake = false;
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
                           : "Server unreachable: offline, only device commands work.");
  }
  serverReachable = reached;
}

int sendTestMessage(bool waitForConnection) {
  JsonDocument document;
  document["device_id"] = DEVICE_ID;
  document["message"] = "Hello from ESP32";

  String payload;
  serializeJson(document, payload);
  return postJson("/api/v1/devices/test-message", payload, waitForConnection);
}

int sendHeartbeat(bool waitForConnection) {
  JsonDocument document;
  document["device_id"] = DEVICE_ID;
  document["firmware_version"] = FIRMWARE_VERSION;
  document["uptime_seconds"] = millis() / 1000;
  document["wifi_rssi"] = WiFi.RSSI();

  String payload;
  serializeJson(document, payload);
  return postJson("/api/v1/devices/heartbeat", payload, waitForConnection);
}

// Never blocks: Wi-Fi reconnects in the background, the clock is set by SNTP
// in the background, and the heartbeat runs in networkTask.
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
}

// The test message and syncs (or heartbeats) run in their own task, because opening a
// new HTTPS connection takes about 6 s over the slow link to the VPS and
// would stall listening. The task also reopens a dropped connection right
// away, so the next question finds it ready. It never waits for the
// connection: if a question is using it, the heartbeat is simply later.
void networkTask(void*) {
  for (;;) {
    vTaskDelay(pdMS_TO_TICKS(250));
    if (!backendReady()) {
      continue;
    }
    runQueuedCommandCheck();
    const unsigned long now = millis();
    if (!testMessageSent) {
      if (testAttempted && now - lastTestAttempt < HTTP_RETRY_MS) {
        continue;
      }
      const int statusCode = sendTestMessage(false);
      if (statusCode == BACKEND_BUSY) {
        continue;
      }
      testAttempted = true;
      lastTestAttempt = millis();
      lastHeartbeat = lastTestAttempt;
      noteServerResult(statusCode);
      testMessageSent = statusCode == 200;
      continue;
    }
    const bool sync = panelSyncSupported();
    const unsigned long interval = !sync              ? HEARTBEAT_INTERVAL_MS
                                   : serverReachable ? PANEL_SYNC_INTERVAL_MS
                                                     : HTTP_RETRY_MS;
    const bool due =
        !heartbeatAttempted || panelSyncWanted() || now - lastHeartbeat >= interval;
    const bool reconnect =
        serverReachable && now - lastHeartbeat >= RECONNECT_AFTER_MS && !backendConnected();
    if (!due && !reconnect) {
      continue;
    }
    const int statusCode =
        sync ? panelSync(FIRMWARE_VERSION, assistantAwake) : sendHeartbeat(false);
    if (statusCode == BACKEND_BUSY) {
      continue;
    }
    heartbeatAttempted = true;
    lastHeartbeat = millis();
    noteServerResult(statusCode);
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
  Serial.println("  v<0-100>  speaker volume in % (saved; default 50; v alone prints it)");
  Serial.println("  c <wall|roof|fan|socket> <on|off|toggle>   c all <on|off>   c status   c polarity <low|high>");
  Serial.println("  k  contact test: is the wire on GPIO15 connected to GND? (find NO/NC)");
  Serial.println("  V<text>  treat text as recognized speech (e.g. Vturn on the fan and the socket)");
  Serial.println("  P<path>  play a reply WAV from the server (sent by tools/voice_client.py --esp)");
  Serial.println("  S  stop the reply that is playing");
  Serial.println("  T<0.4-0.99>  wake word threshold (lower wakes more easily; T0 = model default)");
  Serial.println("  i  on-board speech: wake threshold and last command heard");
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

void goToSleep(const char* reason, bool announce = true) {
  assistantAwake = false;
  ledSetMode(LedMode::Asleep);
  Serial.printf("Going to sleep (%s).\n", reason);
  printListeningState();
  if (announce) {
    playPrompt(Prompt::Sleep);
  }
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
    // The recognizer pauses until the first sound and then listens for the
    // wake word only, so "Alexa" can interrupt the reply but its words can't
    // switch anything.
    speechSetCommandListening(CommandListening::Off);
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
void answerUtterance(const int16_t* pcm, size_t sampleCount, bool verifyWake) {
  WakeWord wakeWord = WakeWord::Off;
  if (wakeWordEnabled) {
    const bool trusted = (assistantAwake || speechReady()) && !verifyWake;
    wakeWord = trusted ? WakeWord::Optional : WakeWord::Required;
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
  if (statusCode == 200 && result.status == "no_wake_word" && verifyWake && assistantAwake) {
    goToSleep("woke by mistake: the server heard no \"Alexa\"", false);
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

void switchHeard(const HeardCommand& heard) {
  switchDevices(heard.onMask, heard.offMask);
}

// Carries out a command recognized on the board, without the server.
void runBoardCommand(const HeardCommand& heard) {
  commandPending = false;
  speechSetCommandListening(CommandListening::Off);  // not its own "Light on."
  Serial.printf("Command heard on the board: %s (probability %.2f).\n",
                speechCommandName(heard).c_str(), heard.probability);
  switch (heard.command) {
    case SpeechCommand::Switch:
      ledFlashCommand();
      switchHeard(heard);
      lastQuestionAt = millis();
      break;
    case SpeechCommand::Sleep:
      goToSleep("you asked");
      break;
    default:
      break;
  }
  listenFlush();
}

// Online, every command the board carries out is also sent to the server in
// the background (the network task), and the board corrects itself if the
// transcript says more or something else: "turn on the fan and the socket"
// heard on the board as "fan on" gets the socket switched about 5 s later; a
// device the server heard the other way is flipped; "don't turn on the fan"
// (a question or negation) gets the fan switched back. One check at a time.
struct CommandCheck {
  int16_t* pcm = nullptr;  // PSRAM copy of the utterance
  size_t samples = 0;
  uint8_t boardOn = 0;     // what the board switched on ...
  uint8_t boardOff = 0;    // ... and off
  uint8_t before = 0;      // relays that were on before that
  uint32_t changes = 0;    // relaysChangeCount() right after it
  int statusCode = 0;      // filled in by the network task
  TurnResult result;
};
CommandCheck commandCheck;
std::atomic<bool> checkQueued{false};  // main loop -> network task
std::atomic<bool> checkDone{false};    // network task -> main loop

void queueCommandCheck(const int16_t* pcm, size_t samples, const HeardCommand& heard,
                       uint8_t before) {
  if (checkQueued || checkDone) {
    Serial.println("Server check skipped: one is still running.");
    return;
  }
  int16_t* copy = static_cast<int16_t*>(ps_malloc(samples * sizeof(int16_t)));
  if (copy == nullptr) {
    return;
  }
  memcpy(copy, pcm, samples * sizeof(int16_t));
  commandCheck = CommandCheck();
  commandCheck.pcm = copy;
  commandCheck.samples = samples;
  commandCheck.boardOn = heard.onMask;
  commandCheck.boardOff = heard.offMask;
  commandCheck.before = before;
  commandCheck.changes = relaysChangeCount();
  checkQueued = true;
}

// Runs in the network task.
void runQueuedCommandCheck() {
  if (!checkQueued) {
    return;
  }
  commandCheck.statusCode =
      postAssistantTurn(commandCheck.pcm, commandCheck.samples * sizeof(int16_t),
                        &commandCheck.result, WakeWord::Optional);
  noteServerResult(commandCheck.statusCode);
  checkQueued = false;
  checkDone = true;
}

void applyServerCorrection(uint8_t onMask, uint8_t offMask, const char* why) {
  Serial.printf("Server check: %s.\n", why);
  speechSetCommandListening(CommandListening::Off);  // not its own "Fan on."
  ledFlashCommand();
  switchDevices(onMask, offMask);
  listenFlush();
}

// Runs in the main loop once the network task is done.
void finishCommandCheck() {
  if (!checkDone) {
    return;
  }
  const CommandCheck& c = commandCheck;
  free(c.pcm);
  checkDone = false;
  if (c.statusCode != 200) {
    Serial.printf("Server check failed (%d): keeping the board's command.\n", c.statusCode);
    return;
  }
  const String& text = c.result.recognizedText;
  if (relaysChangeCount() != c.changes) {
    Serial.printf("Server check (\"%s\") ignored: the relays were switched again since.\n",
                  text.c_str());
    return;
  }
  const uint8_t touched = c.boardOn | c.boardOff;
  const CommandPlan plan = planVoiceCommand(text);
  if (plan.kind == CommandPlan::Switch) {
    // Only adds to or flips what the board did: what the server didn't
    // mention stays (the recording can miss the start of a sentence the
    // board heard, and the board never switched a wrong device in tests).
    const uint8_t addOn = plan.onMask & ~c.boardOn;
    const uint8_t addOff = plan.offMask & ~c.boardOff;
    if (addOn == 0 && addOff == 0) {
      Serial.printf("Server check: \"%s\" agrees.\n", text.c_str());
      return;
    }
    char why[160];
    snprintf(why, sizeof(why), "the server heard \"%s\", correcting", text.c_str());
    applyServerCorrection(addOn, addOff, why);
    return;
  }
  if (plan.rejected) {
    char why[160];
    snprintf(why, sizeof(why), "the server heard \"%s\", not a command: undoing", text.c_str());
    applyServerCorrection(touched & c.before, touched & ~c.before, why);
    return;
  }
  Serial.printf("Server check: no command in \"%s\"; keeping the board's command.\n", text.c_str());
}

// Whether the utterance that just ended was a command the board recognized
// and may carry out itself. Online, anything else goes to the server, whose
// allow-list also handles questions, negations, combinations and other
// devices; offline, short phrases count too (and the board can't tell a
// combination: it carries out the part it heard and says so).
BoardDecision takeBoardCommand(unsigned long durationMs, HeardCommand* heard, bool online) {
  const unsigned long endedAt = millis();
  const unsigned long waitUntil = endedAt + COMMAND_RESULT_WAIT_MS;
  while (!commandPending && millis() < waitUntil) {
    HeardCommand late;
    if (speechTakeCommand(&late)) {
      pendingCommand = late;
      commandPending = true;
    } else {
      delay(10);
    }
  }
  if (!commandPending) {
    return BoardDecision::None;
  }
  commandPending = false;
  *heard = pendingCommand;
  // Heard during this utterance (it ended at most a second ago).
  if (millis() - heard->heardAt > durationMs + COMMAND_RESULT_WAIT_MS + 1000) {
    return BoardDecision::None;
  }
  const long tailMs = static_cast<long>(endedAt - heard->heardAt);
  const char* reason = nullptr;
  if (online && tailMs > static_cast<long>(COMMAND_TAIL_MAX_MS)) {
    reason = "more was said after it";
  } else if (online && heard->bare) {
    reason = "a short phrase, which questions also match";
  } else if (heard->probability < LOCAL_COMMAND_MIN_PROBABILITY) {
    reason = "not sure enough";
  } else if (online && durationMs > LOCAL_COMMAND_MAX_MS) {
    reason = "said within a longer sentence";
  }
  if (reason == nullptr) {
    Serial.printf("Board heard \"%s\" (%.2f), %ld ms before the end of the utterance.\n",
                  speechCommandName(*heard).c_str(), heard->probability, tailMs);
    return BoardDecision::Run;
  }
  Serial.printf("Board heard \"%s\" (%.2f) but %s: asking the server.\n",
                speechCommandName(*heard).c_str(), heard->probability, reason);
  return BoardDecision::AskServer;
}

void handleUtterance(const int16_t* pcm, size_t sampleCount) {
  const unsigned long durationMs = sampleCount * 1000UL / MIC_SAMPLE_RATE_HZ;
  // The wake word that woke the board fired well inside this recording (as
  // when a sentence only sounded like "Alexa"). Usually "Alexa" is recorded
  // on its own or fires before the question's recording starts; then the
  // question is sent as it is.
  const bool verifyWake = verifyNextWake && millis() - wakeHeardAt + WAKE_INSIDE_MARGIN_MS < durationMs;
  verifyNextWake = false;
  if (speechReady() && wakeWordEnabled) {
    if (awaitingOfflineCommand) {
      HeardCommand heard;
      if (takeBoardCommand(durationMs, &heard, false) == BoardDecision::Run) {
        onOfflineCommand(heard);
      }
      return;  // otherwise ("Alexa" on its own) the command window goes on
    }
    if (!assistantAwake) {
      Serial.printf("Heard %.1f s of speech while asleep: not sent.\n", durationMs / 1000.0f);
      return;
    }
  }
  if (speechReady()) {
    const bool online = serverOnline();
    HeardCommand heard;
    if (takeBoardCommand(durationMs, &heard, online) == BoardDecision::Run) {
      const uint8_t before = relaysOnMask();
      runBoardCommand(heard);
      if (online && heard.command == SpeechCommand::Switch) {
        queueCommandCheck(pcm, sampleCount, heard, before);
      }
      return;
    }
  }
  if (speechReady() && wakeWordEnabled && durationMs < WAKE_ONLY_MAX_MS &&
      millis() - wakeHeardAt < durationMs + 1000) {
    Serial.println("Listening for your question...");
    return;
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
  answerUtterance(pcm, sampleCount, verifyWake);
  listenFlush();  // drop the reply's own sound and the audio buffered meanwhile
  Serial.println("Listening...");
}

void onWakeWord() {
  wakeHeardAt = millis();
  if (!wakeWordEnabled) {
    return;
  }
  if (awaitingOfflineCommand || (!serverOnline() && !assistantAwake)) {
    // The recognizer is already listening for a device command after it.
    if (!awaitingOfflineCommand) {
      offlineCommandSince = millis();
    }
    awaitingOfflineCommand = true;
    ledSetMode(LedMode::Awake);
    Serial.println("Wake word heard. Offline: say a device command (\"turn on the fan\").");
    return;
  }
  Serial.println("Wake word heard.");
  if (assistantAwake) {
    lastQuestionAt = millis();  // also stops a reply that is playing
  } else {
    verifyNextWake = speechReady();
    wakeUp();
  }
}

void finishOfflineCommand() {
  awaitingOfflineCommand = false;
  ledSetMode(LedMode::Asleep);
  listenFlush();
}

void onOfflineCommand(const HeardCommand& heard) {
  switch (heard.command) {
    case SpeechCommand::Switch:
      Serial.printf("Offline command heard on the board: %s (probability %.2f).\n",
                    speechCommandName(heard).c_str(), heard.probability);
      ledFlashCommand();
      switchHeard(heard);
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

// Asleep, commands are listened for in the window after the wake word;
// awake (or with the wake word off), all the time.
void updateCommandListening() {
  const bool always = !wakeWordEnabled || assistantAwake;
  speechSetCommandListening(always ? CommandListening::Continuous : CommandListening::AfterWake);
}

// Decided when the utterance ends (takeBoardCommand): the recognizer may
// report a command before the sentence is over.
void onCommandHeard(const HeardCommand& heard) {
  pendingCommand = heard;
  commandPending = true;
}

void handleSpeechEvents() {
  if (!speechReady()) {
    return;
  }
  updateCommandListening();
  if (speechTakeWake()) {
    onWakeWord();
  }
  HeardCommand heard;
  if (speechTakeCommand(&heard)) {
    onCommandHeard(heard);
  }
  const bool timedOut = speechTakeTimeout();
  if (awaitingOfflineCommand &&
      (timedOut || millis() - offlineCommandSince >= OFFLINE_COMMAND_MAX_MS)) {
    Serial.println("No device command heard. Offline, questions can't be answered.");
    playPrompt(Prompt::Offline);
    finishOfflineCommand();
  }
  // A command heard without an utterance (too quiet for listening to record
  // it, or listening off) is still carried out: online only full phrases.
  if (commandPending && !listenCapturing() &&
      millis() - pendingCommand.heardAt >= LONE_COMMAND_DELAY_MS) {
    commandPending = false;
    if (pendingCommand.probability < LOCAL_COMMAND_MIN_PROBABILITY) {
      return;
    }
    if (awaitingOfflineCommand) {
      onOfflineCommand(pendingCommand);
    } else if (!pendingCommand.bare || !serverOnline()) {
      runBoardCommand(pendingCommand);
    }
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
      case 'v': {
        const String value = readCommandLine();
        if (!value.isEmpty()) {
          const long percent = value.toInt();
          if (!isDigit(value[0]) || percent > 100) {
            Serial.println("Volume refused (use v0-v100).");
            break;
          }
          speakerSetVolume(static_cast<uint8_t>(percent));
        }
        Serial.printf("Speaker volume %u%%.\n", speakerVolume());
        break;
      }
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
      case 'T': {
        const float threshold = readCommandLine().toFloat();
        if (speechSetWakeThreshold(threshold)) {
          Serial.printf("Wake word threshold %.2f%s.\n", threshold,
                        threshold <= 0.0f ? " (model default)" : "");
        } else {
          Serial.println("Wake word threshold refused (use 0.4-0.99, or 0 for the default).");
        }
        break;
      }
      case 'M': {
        const float threshold = readCommandLine().toFloat();
        speechSetCommandThreshold(threshold);
        Serial.printf("Command threshold %.2f.\n", threshold);
        break;
      }
      case 'i': {
        const HeardCommand last = speechLastCommand();
        Serial.printf("On-board speech %s. Wake threshold %.2f%s. Last command: %s",
                      speechReady() ? "running" : "off", speechWakeThreshold(),
                      speechWakeThreshold() <= 0.0f ? " (model default)" : "",
                      speechCommandName(last).c_str());
        if (last.command != SpeechCommand::None) {
          Serial.printf(" (%s phrase, probability %.2f, %lu s ago)", last.bare ? "short" : "full",
                        last.probability, (millis() - last.heardAt) / 1000);
        }
        Serial.println(".");
        const sr_engine_stats_t st = sr_engine_stats();
        Serial.printf("Windows: %lu from speech, %lu ended by silence, %lu timeouts, %lu commands; last cache %lu samples.\n",
                      (unsigned long)st.speech_windows, (unsigned long)st.silence_ends,
                      (unsigned long)st.timeouts, (unsigned long)st.detections,
                      (unsigned long)st.last_cache_samples);
        break;
      }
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
  Serial.printf("Speaker volume %u%%.\n", speakerVolume());

  WiFi.mode(WIFI_STA);
  WiFi.persistent(false);
  WiFi.setAutoReconnect(true);
  backendBegin();
  // Same core and priority as loop(), so the speech feed task (core 0) keeps
  // its core during the TLS handshake.
  xTaskCreatePinnedToCore(networkTask, "network", 12 * 1024, nullptr, 1, nullptr, 1);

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

  finishCommandCheck();  // not mid-sentence (returned above while capturing)
  panelApplyCommands();
  maintainNetwork();

  if (!streamingAudio) {
    delay(20);
  }
}
