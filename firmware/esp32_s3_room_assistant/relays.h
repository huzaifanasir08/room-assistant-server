#pragma once

#include <Arduino.h>

// Four relays on one 4-channel relay board (optocoupler inputs, 5 V coils):
//   IN1->GPIO11 wall light, IN2->GPIO12 roof light, IN3->GPIO13 fan,
//   IN4->GPIO14 socket; VCC->5 V from the phone charger (not the ESP32's 5V
//   pin), GND shared with the ESP32.
// 220 V side, per relay: live (through a fuse) -> COM, NO -> the device's
// live; NC unused. Each contact is rated 10 A / 250 V AC.
//
// Relay boards come in two kinds: "active low" (IN pulled to GND turns the
// relay on, most optocoupler boards) and "active high". The default is
// active low, driven open-drain so the relays stay off while the ESP32 boots.
// If a relay only clicks with IN on 3V3, run "c polarity high" once; the
// choice is saved in flash and applies to all four.

constexpr size_t RELAY_COUNT = 4;

struct RelayChannel {
  const char* name;   // used in commands, e.g. "light"
  const char* label;  // human-readable, e.g. "Light"
  int8_t pin;
};

extern const RelayChannel RELAYS[RELAY_COUNT];

// Indexes into RELAYS, and bit masks of several relays.
constexpr size_t RELAY_WALL = 0;
constexpr size_t RELAY_ROOF = 1;
constexpr size_t RELAY_FAN = 2;
constexpr size_t RELAY_SOCKET = 3;
constexpr uint8_t relayBit(size_t index) { return static_cast<uint8_t>(1u << index); }
constexpr uint8_t RELAYS_LIGHTS = relayBit(RELAY_WALL) | relayBit(RELAY_ROOF);
constexpr uint8_t RELAYS_ALL = (1u << RELAY_COUNT) - 1;

void relaysBegin();  // relay off; safe to call before Serial.begin()
void relaysPrintPins();
void relaySet(size_t index, bool on);
// Switches every relay in `mask` (a few ms apart, so the coils don't all pull
// in at once).
void relaysApply(uint8_t mask, bool on);
bool relayIsOn(size_t index);
// The relays that are on, as a mask.
uint8_t relaysOnMask();
// Counts every relaySet (also "unchanged" ones), so a caller can tell whether
// anything was switched since it last looked.
uint32_t relaysChangeCount();
void relaysPrintStatus();

// Manual command: "<wall|roof|fan|socket|all> <on|off>", "<name> toggle",
// "status", "polarity", "polarity low" or "polarity high".
// Returns false (and prints usage) if the command is not understood.
bool relayManualCommand(const String& command);

// Contact tester for finding NO/NC on unlabeled terminals without a
// multimeter: wire one terminal to GPIO15 and another to GND; 'k' prints
// whether they are connected. Low voltage only, never with 220 V attached.
constexpr int8_t CONTACT_TEST_PIN = 15;
void relayContactTest();
