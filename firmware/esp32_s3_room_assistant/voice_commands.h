#pragma once

#include <Arduino.h>

// Turns recognized speech into relay actions using a fixed allow-list. The
// language model's reply is never used to control anything.
//
// Accepted: short phrases with exactly one of "on"/"off", the light ("the
// light", "the lights", "the lamp", "everything") and a command verb ("turn",
// "switch", ...), or bare forms such as "light off".
// Rejected: questions, negations, mixed on/off, devices that are not connected.

enum class VoiceCommandResult { None, Executed, Ambiguous };

// Parses `text`; if it is a command, switches the relays and plays a
// confirmation beep. Prints exactly one of "Command executed: ...",
// "Ambiguous command: ..." or "No voice command." so callers can tell.
VoiceCommandResult handleVoiceCommand(const String& text);

// True for a fixed sleep phrase such as "go to sleep", "stop listening",
// "goodbye" or "good night". Questions and negations ("why do you sleep?",
// "don't go to sleep") never count.
bool isSleepCommand(const String& text);
