#include <Arduino.h>
#include <ArduinoJson.h>
#include <WiFi.h>
#include <time.h>

#include "backend.h"
#include "mic.h"
#include "secrets.h"

// Arduino IDE board settings: ESP32S3 Dev Module, Flash Size 16MB,
// PSRAM "OPI PSRAM", USB CDC On Boot "Enabled".

constexpr const char* FIRMWARE_VERSION = "0.2.0";

constexpr unsigned long WIFI_RETRY_MS = 10000;
constexpr unsigned long CLOCK_RETRY_MS = 60000;
constexpr unsigned long HTTP_RETRY_MS = 10000;
constexpr unsigned long HEARTBEAT_INTERVAL_MS = 30000;
constexpr unsigned long CONNECT_TIMEOUT_MS = 15000;
constexpr unsigned long NTP_TIMEOUT_MS = 15000;
constexpr uint32_t RECORD_SECONDS = 5;
constexpr uint32_t METER_INTERVAL_MS = 250;

bool wifiAttempted = false;
bool clockAttempted = false;
bool clockReady = false;
bool testMessageSent = false;
bool testAttempted = false;
bool heartbeatAttempted = false;
bool meterEnabled = false;
unsigned long lastWifiAttempt = 0;
unsigned long lastClockAttempt = 0;
unsigned long lastTestAttempt = 0;
unsigned long lastHeartbeat = 0;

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
  Serial.println("  m  toggle level meter (RMS/peak every 250 ms)");
  Serial.println("  r  record 5 s and print stats (no upload)");
  Serial.println("  s  record 5 s, print stats, send to /api/v1/assistant/turn");
  Serial.println("  +  more mic gain    -  less mic gain");
  Serial.println("  h  this help");
}

void recordAndReport(bool upload) {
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
    postAssistantTurn(pcm, sampleCount * sizeof(int16_t));
  }
  free(pcm);
}

void changeGain(int shiftDelta) {
  micSetShift(micShift() + shiftDelta);
  Serial.printf("Mic shift now %d (lower = louder).\n", micShift());
}

void handleSerialCommands() {
  while (Serial.available() > 0) {
    const char command = static_cast<char>(Serial.read());
    switch (command) {
      case 'm':
        meterEnabled = !meterEnabled;
        Serial.printf("Level meter %s.\n", meterEnabled ? "on" : "off");
        break;
      case 'r':
        recordAndReport(false);
        break;
      case 's':
        recordAndReport(true);
        break;
      case '+':
        changeGain(-1);
        break;
      case '-':
        changeGain(+1);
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

void setup() {
  Serial.begin(115200);
  delay(500);
  Serial.printf("\nRoom Assistant ESP32-S3 firmware %s\n", FIRMWARE_VERSION);
  Serial.printf("PSRAM: %s (%u bytes free)\n", psramFound() ? "found" : "NOT FOUND",
                static_cast<unsigned>(ESP.getFreePsram()));

  WiFi.mode(WIFI_STA);
  WiFi.persistent(false);
  WiFi.setAutoReconnect(true);

  micBegin();
  printHelp();
}

void loop() {
  handleSerialCommands();

  // The meter's 250 ms read paces the loop, so it skips the idle delay below.
  if (meterEnabled && micReady()) {
    printAudioStats("Level:", micMeasure(METER_INTERVAL_MS));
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
    if (!meterEnabled) {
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

  if (!meterEnabled) {
    delay(100);
  }
}
