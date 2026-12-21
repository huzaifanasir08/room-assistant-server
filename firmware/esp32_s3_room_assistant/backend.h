#pragma once

#include <Arduino.h>

#include "speaker.h"

// True when BACKEND_BASE_URL uses https:// (certificate validation is then
// required, so the clock must be synchronized first).
bool backendUsesTls();

// POSTs a JSON body and prints the response. Returns the HTTP status code or a
// negative HTTPClient error.
int postJson(const char* path, const String& payload);

// POSTs one complete utterance (16 kHz mono s16le PCM, no WAV header) to
// /api/v1/assistant/turn and prints the recognized text and reply.
struct TurnResult {
  String recognizedText;
  String audioPath;  // reply WAV, for playReplyAudio
};

// Returns the HTTP status code or a negative HTTPClient error. On success,
// `result` (if given) receives the recognized text and reply audio path.
int postAssistantTurn(const int16_t* pcm, size_t bytes, TurnResult* result = nullptr);

// Downloads a reply WAV (/api/v1/assistant/turns/<id>/audio) and plays it on
// the speaker. Prints "Playback done." or "Playback failed: ...".
// Downloads and plays a reply WAV. Prints "Playback done.", "Playback
// stopped." or "Playback failed: ...". `shouldStop` can end playback early.
bool playReplyAudio(const String& path, StopCheck shouldStop = nullptr);
