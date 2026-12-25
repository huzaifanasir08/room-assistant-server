#pragma once

#include <Arduino.h>

// Turns recognized speech into relay actions using a fixed allow-list. The
// language model's reply is never used to control anything.
//
// Devices: "wall light", "roof light" (also ceiling/main/top light), "fan",
// "socket" (also plug/outlet); "the light(s)" alone or "both/all lights" means
// both lights; "everything" or "all" alone means all four.
// Accepted: a command verb ("turn", "switch", ...) or only command words
// ("lights off", "fan and socket on"), with "on"/"off". Clauses split at
// "and"/"then": "turn on the fan and turn off the socket" does both; a clause
// without "on"/"off" takes it from the clause before (or after): "turn on the
// fan and the socket", "turn the fan and the socket on".
// Rejected: anything ending in "?", negations, question words, "except"/"but",
// on and off in one clause, a device asked to be both, devices that are not
// connected (TV, AC, heater).

struct CommandPlan {
  enum Kind { None, Switch, Refused, NotConnected };
  Kind kind = None;
  uint8_t onMask = 0;   // relays to switch on (relays.h bits)
  uint8_t offMask = 0;  // relays to switch off
  const char* reason = "";  // why it was refused, or the missing device
  // None because it was a question, negation or exception ("is the fan on?",
  // "don't turn on the fan"), not because no command words were heard.
  bool rejected = false;
};

// Parses `text` without switching anything.
CommandPlan planVoiceCommand(const String& text);

enum class VoiceCommandResult { None, Executed, Ambiguous };

// Parses `text`; if it is a command, switches the relays and plays a
// spoken confirmation. Prints exactly one of "Command executed: ...",
// "Ambiguous command: ..." or "No voice command." so callers can tell.
VoiceCommandResult handleVoiceCommand(const String& text);

// Switches the relays in onMask on and those in offMask off, prints
// "Command executed: Fan ON, Socket OFF" and says it ("Fan on." "Socket
// off."). Used by the text commands above and the on-board commands.
void switchDevices(uint8_t onMask, uint8_t offMask);

// True for a fixed sleep phrase such as "go to sleep", "stop listening",
// "goodbye" or "good night". Questions and negations ("why do you sleep?",
// "don't go to sleep") never count.
bool isSleepCommand(const String& text);
