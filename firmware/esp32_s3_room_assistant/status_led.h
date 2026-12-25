#pragma once

#include <Arduino.h>

// The DevKitC-1's RGB LED (GPIO48) shows what the assistant is doing, so it
// can be used without the serial monitor (and while the speaker is silent):
//   off = asleep, blue = awake, yellow = thinking (waiting for the server),
//   green flash = device command done, short red blink every 2 s = offline.
enum class LedMode { Asleep, Awake, Thinking };

void ledSetMode(LedMode mode);
void ledFlashCommand();       // green for 0.4 s, then back to the mode
void ledUpdate(bool offline);  // call from loop(): blinking and the flash
