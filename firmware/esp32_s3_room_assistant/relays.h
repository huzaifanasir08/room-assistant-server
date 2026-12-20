#pragma once

#include <Arduino.h>

// One relay module (Songle SRD-05VDC-SL-C) switching a light.
// Wiring: IN->GPIO11, VCC->5V, GND->GND. Its coil needs 5 V; 3V3 is not enough.
// 220 V side: live (through a fuse) -> COM, NO -> appliance live; NC unused.
//
// Single-relay boards come in two kinds: "active low" (IN pulled to GND turns
// the relay on) and "active high" (IN at 3.3 V turns it on). The default is
// active low, driven open-drain so the relay stays off while the ESP32 boots.
// If the relay only clicks with IN on 3V3, run "c polarity high" once; the
// choice is saved in flash.

constexpr size_t RELAY_COUNT = 1;

struct RelayChannel {
  const char* name;   // used in commands, e.g. "light"
  const char* label;  // human-readable, e.g. "Light"
  int8_t pin;
};

extern const RelayChannel RELAYS[RELAY_COUNT];

constexpr size_t RELAY_LIGHT = 0;  // index into RELAYS

void relaysBegin();  // relay off; safe to call before Serial.begin()
void relaysPrintPins();
void relaySet(size_t index, bool on);
bool relayIsOn(size_t index);
void relaysPrintStatus();

// Manual command: "light on", "light off", "light toggle", "all off",
// "status", "polarity", "polarity low" or "polarity high".
// Returns false (and prints usage) if the command is not understood.
bool relayManualCommand(const String& command);

// Contact tester for finding NO/NC on unlabeled terminals without a
// multimeter: wire one terminal to GPIO15 and another to GND; 'k' prints
// whether they are connected. Low voltage only, never with 220 V attached.
constexpr int8_t CONTACT_TEST_PIN = 15;
void relayContactTest();
