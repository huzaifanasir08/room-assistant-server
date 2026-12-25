#include "relays.h"

#include <Preferences.h>
#include <driver/gpio.h>

const RelayChannel RELAYS[RELAY_COUNT] = {
    {"wall", "Wall light", 11},
    {"roof", "Roof light", 12},
    {"fan", "Fan", 13},
    {"socket", "Socket", 14},
};

namespace {

constexpr const char* PREFS_NAMESPACE = "relays";
constexpr const char* PREFS_ACTIVE_HIGH = "activeHigh";

bool states[RELAY_COUNT] = {};
uint32_t changeCount = 0;
bool activeHigh = false;

void drive(size_t index, bool on) {
  if (activeHigh) {
    digitalWrite(RELAYS[index].pin, on ? HIGH : LOW);
  } else {
    // Pull IN low for on; release it (high-Z) for off, so the module's own
    // pull-up keeps the relay off.
    digitalWrite(RELAYS[index].pin, on ? LOW : HIGH);
  }
}

// Sets the pin up in its "off" state. The level is latched before the pin
// becomes an output, so the relay never sees an "on" pulse.
void configurePin(size_t index) {
  const gpio_num_t pin = static_cast<gpio_num_t>(RELAYS[index].pin);
  if (activeHigh) {
    gpio_set_level(pin, 0);
    pinMode(RELAYS[index].pin, OUTPUT);
  } else {
    gpio_set_level(pin, 1);
    pinMode(RELAYS[index].pin, OUTPUT_OPEN_DRAIN);
  }
  drive(index, false);
  states[index] = false;
}

void configureAll() {
  for (size_t i = 0; i < RELAY_COUNT; ++i) {
    configurePin(i);
  }
}

const char* polarityName() {
  return activeHigh ? "active high (IN at 3.3 V = on)" : "active low (IN at GND = on)";
}

int indexForName(const String& name) {
  for (size_t i = 0; i < RELAY_COUNT; ++i) {
    if (name == RELAYS[i].name) {
      return static_cast<int>(i);
    }
  }
  return -1;
}

void printUsage() {
  Serial.println("Relay commands: c <wall|roof|fan|socket> <on|off|toggle>, c all <on|off>, "
                 "c status, c polarity <low|high>");
}

bool setPolarity(const String& value) {
  if (value != "low" && value != "high") {
    printUsage();
    return false;
  }
  activeHigh = value == "high";
  Preferences prefs;
  prefs.begin(PREFS_NAMESPACE, false);
  prefs.putBool(PREFS_ACTIVE_HIGH, activeHigh);
  prefs.end();
  configureAll();
  Serial.printf("Relay polarity saved: %s. All relays are now off.\n", polarityName());
  return true;
}

}  // namespace

void relaysBegin() {
  Preferences prefs;
  prefs.begin(PREFS_NAMESPACE, true);
  activeHigh = prefs.getBool(PREFS_ACTIVE_HIGH, false);
  prefs.end();
  configureAll();
}

void relaysPrintPins() {
  for (size_t i = 0; i < RELAY_COUNT; ++i) {
    Serial.printf("Relay: %s on GPIO%d, %s, off\n", RELAYS[i].label, RELAYS[i].pin, polarityName());
  }
}

void relaySet(size_t index, bool on) {
  if (index >= RELAY_COUNT) {
    return;
  }
  drive(index, on);
  changeCount++;
  const bool changed = states[index] != on;
  states[index] = on;
  Serial.printf("%s %s%s\n", RELAYS[index].label, on ? "ON" : "OFF", changed ? "" : " (unchanged)");
}

void relaysApply(uint8_t mask, bool on) {
  bool first = true;
  for (size_t i = 0; i < RELAY_COUNT; ++i) {
    if ((mask & relayBit(i)) == 0) {
      continue;
    }
    if (!first) {
      delay(30);
    }
    first = false;
    relaySet(i, on);
  }
}

bool relayIsOn(size_t index) {
  return index < RELAY_COUNT && states[index];
}

uint8_t relaysOnMask() {
  uint8_t mask = 0;
  for (size_t i = 0; i < RELAY_COUNT; ++i) {
    if (states[i]) {
      mask |= relayBit(i);
    }
  }
  return mask;
}

uint32_t relaysChangeCount() {
  return changeCount;
}

void relaysPrintStatus() {
  for (size_t i = 0; i < RELAY_COUNT; ++i) {
    Serial.printf("  %-10s %s (GPIO%d)\n", RELAYS[i].label, states[i] ? "ON" : "off", RELAYS[i].pin);
  }
  Serial.printf("  Polarity: %s\n", polarityName());
}

bool relayManualCommand(const String& command) {
  String text = command;
  text.trim();
  text.toLowerCase();
  if (text == "status" || text.isEmpty()) {
    relaysPrintStatus();
    return true;
  }
  if (text == "polarity") {
    Serial.printf("Relay polarity: %s\n", polarityName());
    return true;
  }

  const int space = text.indexOf(' ');
  if (space < 0) {
    printUsage();
    return false;
  }
  const String name = text.substring(0, space);
  String action = text.substring(space + 1);
  action.trim();

  if (name == "polarity") {
    return setPolarity(action);
  }

  const bool toggle = action == "toggle";
  if (!toggle && action != "on" && action != "off") {
    printUsage();
    return false;
  }

  if (name == "all") {
    if (toggle) {
      printUsage();
      return false;
    }
    relaysApply(RELAYS_ALL, action == "on");
    return true;
  }

  const int index = indexForName(name);
  if (index < 0) {
    printUsage();
    return false;
  }
  relaySet(index, toggle ? !states[index] : action == "on");
  return true;
}

void relayContactTest() {
  pinMode(CONTACT_TEST_PIN, INPUT_PULLUP);
  delay(5);
  int lowReads = 0;
  constexpr int READS = 20;
  for (int i = 0; i < READS; ++i) {
    if (digitalRead(CONTACT_TEST_PIN) == LOW) {
      ++lowReads;
    }
    delay(1);
  }
  const char* state = lowReads == READS ? "CLOSED (connected to GND)"
                      : lowReads == 0   ? "OPEN"
                                        : "FLICKERING (loose wire?)";
  Serial.printf("Contact test (GPIO%d): %s   [relays on:", CONTACT_TEST_PIN, state);
  bool any = false;
  for (size_t i = 0; i < RELAY_COUNT; ++i) {
    if (relayIsOn(i)) {
      Serial.printf(" %s", RELAYS[i].name);
      any = true;
    }
  }
  Serial.println(any ? "]" : " none]");
}
