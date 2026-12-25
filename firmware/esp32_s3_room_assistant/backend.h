#pragma once

#include <Arduino.h>

#include "speaker.h"

// True when BACKEND_BASE_URL uses https:// (certificate validation is then
// required, so the clock must be synchronized first).
bool backendUsesTls();

// Call once in setup(), before any request.
void backendBegin();

// Whether the kept connection to the server is open (false if it is in use).
bool backendConnected();

// Returned by postJson(..., false) when another request is using the connection.
constexpr int BACKEND_BUSY = 0;

// POSTs a JSON body and prints the response. Returns the HTTP status code or a
// negative HTTPClient error. Requests share one connection and run one at a
// time; with waitForConnection false, returns BACKEND_BUSY instead of waiting.
// `response`, if given, receives a 200 response's body; `quiet` leaves a 200
// unprinted (errors are always printed).
int postJson(const char* path, const String& payload, bool waitForConnection = true,
             String* response = nullptr, bool quiet = false);

// POSTs one complete utterance (16 kHz mono s16le PCM, no WAV header) to
// /api/v1/assistant/turn, IMA ADPCM-encoded (a quarter of the size; plain PCM
// for a server that refuses it), and prints the recognized text and reply.
// Requests share one kept-open connection.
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

// Downloads and plays a reply WAV (16 kHz IMA ADPCM, or PCM), starting about
// 1 s into the download. Prints "Playback done.", "Playback stopped." or
// "Playback failed: ...". `shouldStop` can end playback early.
// `onPlaybackStart`, if given, runs just before the first sound.
bool playReplyAudio(const String& path, StopCheck shouldStop = nullptr,
                    void (*onPlaybackStart)() = nullptr);
