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
  // "completed" (a reply), "no_wake_word" or "wake_word_only" (no reply).
  String status;
  String sessionId;       // send back as sessionId to continue the conversation
  String recognizedText;  // without the wake phrase when a reply was made
  String audioPath;       // reply WAV, for playReplyAudio
};

// How the server treats the wake phrase ("Alexa", later "Hi Neura"):
// Required = reply only if the utterance opens with it (the device is asleep),
// Optional = strip it if present, Off = leave the transcript as it is.
enum class WakeWord { Off, Required, Optional };

// Returns the HTTP status code or a negative HTTPClient error (server not
// reached). On success, `result` (if given) receives the status, session,
// recognized text and reply audio path. A non-empty `sessionId` continues that
// conversation; the server answers 404 once it has expired.
int postAssistantTurn(const int16_t* pcm, size_t bytes, TurnResult* result = nullptr,
                      WakeWord wakeWord = WakeWord::Off, const String& sessionId = String());

// Downloads and plays a reply WAV. Prints "Playback done.", "Playback
// stopped." or "Playback failed: ...". `shouldStop` can end playback early.
// `onPlaybackStart`, if given, runs after the download, just before playing.
bool playReplyAudio(const String& path, StopCheck shouldStop = nullptr,
                    void (*onPlaybackStart)() = nullptr);
