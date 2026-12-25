#pragma once

#include <Arduino.h>

// Short spoken replies the board plays without the server, recorded with the
// server's Piper voice (voice_clips.h, made by firmware/tools/make_voice_clips.py).
enum class Prompt { LightOn, LightOff, Offline, Sleep, NotConnected, ServerUnreachable };

// Plays the clip on the speaker (blocks for its length, 1-2 s).
void playPrompt(Prompt prompt);
