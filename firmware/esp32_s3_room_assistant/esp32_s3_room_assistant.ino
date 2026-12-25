#include <Arduino.h>
#include <ArduinoJson.h>
#include <WiFi.h>
#include <esp_system.h>
#include <time.h>

#include "backend.h"
#include "listen.h"
#include "mic.h"
#include "relays.h"
#include "secrets.h"
#include "speaker.h"
#include "voice_commands.h"

// Arduino IDE board settings: ESP32S3 Dev Module, Flash Size 16MB,
// PSRAM "OPI PSRAM", USB CDC On Boot "Enabled".

constexpr const char* FIRMWARE_VERSION = "0.8.0";

constexpr unsigned long WIFI_RETRY_MS = 10000;
constexpr unsigned long CLOCK_RETRY_MS = 60000;
constexpr unsigned long HTTP_RETRY_MS = 10000;
constexpr unsigned long HEARTBEAT_INTERVAL_MS = 30000;
constexpr unsigned long CONNECT_TIMEOUT_MS = 15000;
constexpr unsigned long NTP_TIMEOUT_MS = 15000;
constexpr uint32_t RECORD_SECONDS = 5;
constexpr uint32_t METER_INTERVAL_MS = 250;
// Awake mode ends after this long without a question.
constexpr unsigned long AWAKE_TIMEOUT_MS = 60000;
constexpr const char* WAKE_WORD_NAME = "Alexa";

// Declared before any function so the IDE's generated prototypes can use it.
enum class RecordAction { StatsOnly, Upload, DumpToSerial };

bool wifiAttempted = false;
bool clockAttempted = false;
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
unsigned long lastClockAttempt = 0;
unsigned long lastTestAttempt = 0;
unsigned long lastHeartbeat = 0;

// The ESP32 microphone listens from boot. Asleep, only an utterance that opens
// with the wake word is answered ("Alexa, what time is it?" or just "Alexa").
// Awake, every utterance is a question until "go to sleep" or a minute of
// silence. 'a' turns the wake word off: then every utterance is answered.
bool wakeWordEnabled = true;
bool assistantAwake = false;
unsigned long lastQuestionAt = 0;

bool connectToWifi() {
  if (WiFi.status() == WL_CONNECTED) {
    return true;
  }

  Serial.printf("Connecting to Wi-Fi: %s\n", WIFI_SSID);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  const unsigned long startedAt = millis();

  while (WiFi.status() != WL_CONNECTED &&
         millis() - startedAt < CONNECT_TIMEOUT_MS) {
    delay(250);
    Serial.print(".");
  }
  Serial.println();

  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("Wi-Fi connection failed; will retry.");
    return false;
  }

  Serial.print("Wi-Fi connected. IP address: ");
  Serial.println(WiFi.localIP());
  return true;
}

bool synchronizeClock() {
  Serial.println("Synchronizing clock for HTTPS certificate validation...");
  configTime(0, 0, "pool.ntp.org", "time.cloudflare.com");
  const unsigned long startedAt = millis();

  while (millis() - startedAt < NTP_TIMEOUT_MS) {
    if (time(nullptr) > 1704067200) {
      Serial.println("Clock synchronized.");
      return true;
    }
    delay(250);
  }

  Serial.println("Clock synchronization failed; HTTPS requests will wait.");
  return false;
}

// HTTPS needs a valid clock to check the certificate; a LAN http:// server
// does not.
bool backendReady() {
  return WiFi.status() == WL_CONNECTED && (clockReady || !backendUsesTls());
}

bool sendTestMessage() {
  JsonDocument document;
  document["device_id"] = DEVICE_ID;
  document["message"] = "Hello from ESP32";

  String payload;
  serializeJson(document, payload);
  return postJson("/api/v1/devices/test-message", payload) == 200;
}

void sendHeartbeat() {
  JsonDocument document;
  document["device_id"] = DEVICE_ID;
  document["firmware_version"] = FIRMWARE_VERSION;
  document["uptime_seconds"] = millis() / 1000;
  document["wifi_rssi"] = WiFi.RSSI();

  String payload;
  serializeJson(document, payload);
  postJson("/api/v1/devices/heartbeat", payload);
}

void printHelp() {
  Serial.println("Commands:");
  Serial.println("  t  listening with the ESP32 mic on/off (on at boot)");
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
    Serial.printf("Sleeping: say \"%s\" to wake me.\n", WAKE_WORD_NAME);
  }
}

void wakeUp() {
  assistantAwake = true;
  lastQuestionAt = millis();
  printListeningState();
  speakerBeep(1000, 120);
}

void goToSleep(const char* reason) {
  assistantAwake = false;
  Serial.printf("Going to sleep (%s).\n", reason);
  printListeningState();
  speakerBeep(500, 150);
}

void startListening() {
  meterEnabled = false;
  if (listenStart()) {
    assistantAwake = false;
    printListeningState();
  }
}

// A recognized device command is executed locally instead of playing the
// language model's reply, which knows nothing about the relays.
void actOnReply(const TurnResult& result) {
  if (handleVoiceCommand(result.recognizedText) == VoiceCommandResult::None &&
      result.audioPath.length() > 0) {
    playReplyAudio(result.audioPath, stopRequested);
  }
}

void sendTurnAndPlayReply(const int16_t* pcm, size_t sampleCount) {
  TurnResult result;
  if (postAssistantTurn(pcm, sampleCount * sizeof(int16_t), &result) == 200) {
    actOnReply(result);
  }
}

// One utterance from hands-free listening, handled by the sleep/awake state.
void answerUtterance(const int16_t* pcm, size_t sampleCount) {
  WakeWord wakeWord = WakeWord::Off;
  if (wakeWordEnabled) {
    wakeWord = assistantAwake ? WakeWord::Optional : WakeWord::Required;
  }
  TurnResult result;
  if (postAssistantTurn(pcm, sampleCount * sizeof(int16_t), &result, wakeWord) != 200 ||
      result.status == "no_wake_word") {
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

// An "S" waiting on the serial port stops the reply that is playing, so the
// PC can interrupt the assistant when the user asks something new.
bool stopRequested() {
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
  printAudioStats("Heard:", computeAudioStats(pcm, sampleCount));
  if (sendRecordingsToPc) {
    dumpPcmToSerial(pcm, sampleCount * sizeof(int16_t));
  }
  if (!backendReady()) {
    Serial.println("Not sent: waiting for Wi-Fi (and clock sync for HTTPS).");
    return;
  }
  answerUtterance(pcm, sampleCount);
  Serial.println("Listening...");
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
        Serial.printf("Level meter %s.\n", meterEnabled ? "on" : "off");
        break;
      case 'r':
        recordAndReport(RecordAction::StatsOnly);
        break;
      case 's':
        recordAndReport(RecordAction::Upload);
        break;
      case 'w':
        recordAndReport(RecordAction::DumpToSerial);
        break;
      case 'x':
        micPrintRawFrames(64);
        break;
      case 'p':
        micSwapClockPins();
        break;
      case 'l':
        micToggleSlot();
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
        handleVoiceCommand(readCommandLine());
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

  printHelp();
  if (micBegin()) {
    startListening();
  }
}

void loop() {
  handleSerialCommands();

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

  unsigned long now = millis();
  if (WiFi.status() != WL_CONNECTED) {
    clockReady = false;
    if (!wifiAttempted || now - lastWifiAttempt >= WIFI_RETRY_MS) {
   wifiAttempted = true;
      const bool connected = connectToWifi();
      lastWifiAttempt = millis();
      if (connected) {
        clockAttempted = false;
      }
    }
    if (!streamingAudio) {
      delay(100);
    }
    return;
  }

  now = millis();
  if (!clockReady &&
      (!clockAttempted || now - lastClockAttempt >= CLOCK_RETRY_MS)) {
    clockAttempted = true;
    lastClockAttempt = now;
    clockReady = synchronizeClock();
    now = millis();
  }

  if (backendReady() && !testMessageSent &&
      (!testAttempted || now - lastTestAttempt >= HTTP_RETRY_MS)) {
    testAttempted = true;
    lastTestAttempt = now;
    testMessageSent = sendTestMessage();
  }

  now = millis();
  if (backendReady() &&
      (!heartbeatAttempted || now - lastHeartbeat >= HEARTBEAT_INTERVAL_MS)) {
    heartbeatAttempted = true;
    lastHeartbeat = now;
    sendHeartbeat();
  }

  if (!streamingAudio) {
    delay(100);
  }
}
