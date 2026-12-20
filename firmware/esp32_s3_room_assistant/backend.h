#pragma once

#include <Arduino.h>

// True when BACKEND_BASE_URL uses https:// (certificate validation is then
// required, so the clock must be synchronized first).
bool backendUsesTls();

// POSTs a JSON body and prints the response. Returns the HTTP status code or a
// negative HTTPClient error.
int postJson(const char* path, const String& payload);

// POSTs one complete utterance (16 kHz mono s16le PCM, no WAV header) to
// /api/v1/assistant/turn and prints the recognized text and reply.
// Returns the HTTP status code or a negative HTTPClient error.
int postAssistantTurn(const int16_t* pcm, size_t bytes);
