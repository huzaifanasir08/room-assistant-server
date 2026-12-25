#include "panel_sync.h"

#include <ArduinoJson.h>
#include <WiFi.h>

#include "backend.h"
#include "relays.h"
#include "secrets.h"
#include "speaker.h"
#include "status_led.h"

namespace {

constexpr size_t MAX_COMMANDS = 8;

struct PanelCommand {
  enum class Kind : uint8_t { Relay, Volume, Unknown };
  uint64_t id;
  Kind kind;
  uint8_t relay;  // index into RELAYS
  bool on;
  uint8_t volume;
};

// From the network task to the main loop.
portMUX_TYPE lock = portMUX_INITIALIZER_UNLOCKED;
PanelCommand waiting[MAX_COMMANDS];  // under lock
size_t waitingCount = 0;             // under lock
uint64_t appliedId = 0;              // the last command carried out; under lock
uint64_t receivedId = 0;  // the last one handed to the main loop (network task only)
volatile bool supported = true;
volatile bool wanted = false;

PanelCommand readCommand(JsonObjectConst item) {
  PanelCommand command{};
  command.id = item["id"] | static_cast<uint64_t>(0);
  command.kind = PanelCommand::Kind::Unknown;  // still acknowledged, never run
  const char* kind = item["kind"] | "";
  if (strcmp(kind, "relay") == 0) {
    const char* name = item["relay"] | "";
    for (size_t i = 0; i < RELAY_COUNT; ++i) {
      if (strcmp(name, RELAYS[i].name) == 0) {
        command.kind = PanelCommand::Kind::Relay;
        command.relay = static_cast<uint8_t>(i);
        command.on = item["on"] | false;
      }
    }
  } else if (strcmp(kind, "volume") == 0) {
    const int value = item["value"] | -1;
    if (value >= 0 && value <= 100) {
      command.kind = PanelCommand::Kind::Volume;
      command.volume = static_cast<uint8_t>(value);
    }
  }
  return command;
}

// The server sends a command in every sync until the board reports it
// carried out, so ones already handed over are skipped.
void takeCommands(const String& body) {
  JsonDocument document;
  const DeserializationError error = deserializeJson(document, body);
  if (error) {
    Serial.printf("Panel sync: could not read the server's answer (%s).\n", error.c_str());
    return;
  }
  PanelCommand fresh[MAX_COMMANDS];
  size_t count = 0;
  for (JsonObjectConst item : document["commands"].as<JsonArrayConst>()) {
    if (count == MAX_COMMANDS) {
      break;  // the rest come in the next sync
    }
    const PanelCommand command = readCommand(item);
    if (command.id > receivedId) {
      fresh[count++] = command;
    }
  }
  if (count == 0) {
    return;
  }
  portENTER_CRITICAL(&lock);
  for (size_t i = 0; i < count && waitingCount < MAX_COMMANDS; ++i) {
    waiting[waitingCount++] = fresh[i];
    receivedId = fresh[i].id;
  }
  portEXIT_CRITICAL(&lock);
}

void appendPart(String& text, const String& part) {
  if (!text.isEmpty()) {
    text += ", ";
  }
  text += part;
}

}  // namespace

int panelSync(const char* firmwareVersion, bool assistantAwake) {
  JsonDocument document;
  document["device_id"] = DEVICE_ID;
  document["firmware_version"] = firmwareVersion;
  document["uptime_seconds"] = millis() / 1000;
  document["wifi_rssi"] = WiFi.RSSI();
  const uint8_t on = relaysOnMask();
  JsonObject relays = document["relays"].to<JsonObject>();
  for (size_t i = 0; i < RELAY_COUNT; ++i) {
    relays[RELAYS[i].name] = (on & relayBit(i)) != 0;
  }
  document["volume"] = speakerVolume();
  document["awake"] = assistantAwake;
  portENTER_CRITICAL(&lock);
  const uint64_t applied = appliedId;
  portEXIT_CRITICAL(&lock);
  document["applied_command_id"] = applied;

  String payload;
  serializeJson(document, payload);
  String response;
  const int statusCode = postJson("/api/v1/devices/sync", payload, false, &response, true);
  if (statusCode == BACKEND_BUSY) {
    return statusCode;
  }
  wanted = false;
  if (statusCode == 200) {
    takeCommands(response);
  } else if (statusCode == 404) {
    supported = false;
    Serial.println(
        "The server has no device sync (older version): web panel off, heartbeat every 30 s.");
  }
  return statusCode;
}

bool panelSyncSupported() {
  return supported;
}

bool panelSyncWanted() {
  return wanted;
}

void panelApplyCommands() {
  PanelCommand commands[MAX_COMMANDS];
  portENTER_CRITICAL(&lock);
  const size_t count = waitingCount;
  memcpy(commands, waiting, count * sizeof(PanelCommand));
  waitingCount = 0;
  portEXIT_CRITICAL(&lock);
  if (count == 0) {
    return;
  }

  uint8_t onMask = 0;
  uint8_t offMask = 0;
  int volume = -1;
  uint64_t lastId = 0;
  for (size_t i = 0; i < count; ++i) {
    const PanelCommand& command = commands[i];
    lastId = max(lastId, command.id);
    if (command.kind == PanelCommand::Kind::Relay) {
      const uint8_t bit = relayBit(command.relay);
      onMask = command.on ? (onMask | bit) : (onMask & ~bit);
      offMask = command.on ? (offMask & ~bit) : (offMask | bit);
    } else if (command.kind == PanelCommand::Kind::Volume) {
      volume = command.volume;
    }
  }

  String done;
  for (size_t i = 0; i < RELAY_COUNT; ++i) {
    if ((onMask | offMask) & relayBit(i)) {
      appendPart(done, String(RELAYS[i].label) + ((onMask & relayBit(i)) ? " ON" : " OFF"));
    }
  }
  if (onMask != 0) {
    relaysApply(onMask, true);
  }
  if (offMask != 0) {
    relaysApply(offMask, false);
  }
  if (volume >= 0) {
    speakerSetVolume(static_cast<uint8_t>(volume));
    appendPart(done, "volume " + String(volume) + "%");
  }
  if (!done.isEmpty()) {
    Serial.printf("Panel: %s.\n", done.c_str());
  }
  if ((onMask | offMask) != 0) {
    ledFlashCommand();
  }

  portENTER_CRITICAL(&lock);
  appliedId = max(appliedId, lastId);
  portEXIT_CRITICAL(&lock);
  wanted = true;
}
