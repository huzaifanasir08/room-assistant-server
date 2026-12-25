#pragma once

#include <Arduino.h>

// Short spoken replies the board plays without the server, recorded with the
// server's Piper voice (voice_clips.h, made by firmware/tools/make_voice_clips.py).
enum class Prompt {
  WallOn, WallOff, RoofOn, RoofOff, FanOn, FanOff, SocketOn, SocketOff,
  LightsOn, LightsOff, EverythingOn, EverythingOff,
  Offline, Sleep, NotConnected, ServerUnreachable,
};

// Plays the clip on the speaker (blocks for its length, 1-4 s).
void playPrompt(Prompt prompt);

// Says what was switched: "Everything on." for all four relays, "Lights on."
// for both lights, otherwise one clip per relay ("Fan on." "Socket on.").
void sayDevices(uint8_t relayMask, bool on);
