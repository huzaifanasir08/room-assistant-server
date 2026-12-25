#include "backend.h"

#include <ArduinoJson.h>
#include <HTTPClient.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>

#include "secrets.h"
#include "speaker.h"

namespace {

// Let's Encrypt roots: ISRG Root X1 (RSA, SHA-256 fingerprint 96:BC:EC:06...)
// and ISRG Root X2 (ECDSA, 69:72:9B:8E...). The server's chain (YE1 -> Root YE
// -> X2) ends at either, depending on which cross-signature it sends.
const char* ROOT_CA = R"PEM(
-----BEGIN CERTIFICATE-----
MIIFazCCA1OgAwIBAgIRAIIQz7DSQONZRGPgu2OCiwAwDQYJKoZIhvcNAQELBQAw
TzELMAkGA1UEBhMCVVMxKTAnBgNVBAoTIEludGVybmV0IFNlY3VyaXR5IFJlc2Vh
cmNoIEdyb3VwMRUwEwYDVQQDEwxJU1JHIFJvb3QgWDEwHhcNMTUwNjA0MTEwNDM4
WhcNMzUwNjA0MTEwNDM4WjBPMQswCQYDVQQGEwJVUzEpMCcGA1UEChMgSW50ZXJu
ZXQgU2VjdXJpdHkgUmVzZWFyY2ggR3JvdXAxFTATBgNVBAMTDElTUkcgUm9vdCBY
MTCCAiIwDQYJKoZIhvcNAQEBBQADggIPADCCAgoCggIBAK3oJHP0FDfzm54rVygc
h77ct984kIxuPOZXoHj3dcKi/vVqbvYATyjb3miGbESTtrFj/RQSa78f0uoxmyF+
0TM8ukj13Xnfs7j/EvEhmkvBioZxaUpmZmyPfjxwv60pIgbz5MDmgK7iS4+3mX6U
A5/TR5d8mUgjU+g4rk8Kb4Mu0UlXjIB0ttov0DiNewNwIRt18jA8+o+u3dpjq+sW
T8KOEUt+zwvo/7V3LvSye0rgTBIlDHCNAymg4VMk7BPZ7hm/ELNKjD+Jo2FR3qyH
B5T0Y3HsLuJvW5iB4YlcNHlsdu87kGJ55tukmi8mxdAQ4Q7e2RCOFvu396j3x+UC
B5iPNgiV5+I3lg02dZ77DnKxHZu8A/lJBdiB3QW0KtZB6awBdpUKD9jf1b0SHzUv
KBds0pjBqAlkd25HN7rOrFleaJ1/ctaJxQZBKT5ZPt0m9STJEadao0xAH0ahmbWn
OlFuhjuefXKnEgV4We0+UXgVCwOPjdAvBbI+e0ocS3MFEvzG6uBQE3xDk3SzynTn
jh8BCNAw1FtxNrQHusEwMFxIt4I7mKZ9YIqioymCzLq9gwQbooMDQaHWBfEbwrbw
qHyGO0aoSCqI3Haadr8faqU9GY/rOPNk3sgrDQoo//fb4hVC1CLQJ13hef4Y53CI
rU7m2Ys6xt0nUW7/vGT1M0NPAgMBAAGjQjBAMA4GA1UdDwEB/wQEAwIBBjAPBgNV
HRMBAf8EBTADAQH/MB0GA1UdDgQWBBR5tFnme7bl5AFzgAiIyBpY9umbbjANBgkq
hkiG9w0BAQsFAAOCAgEAVR9YqbyyqFDQDLHYGmkgJykIrGF1XIpu+ILlaS/V9lZL
ubhzEFnTIZd+50xx+7LSYK05qAvqFyFWhfFQDlnrzuBZ6brJFe+GnY+EgPbk6ZGQ
3BebYhtF8GaV0nxvwuo77x/Py9auJ/GpsMiu/X1+mvoiBOv/2X/qkSsisRcOj/KK
NFtY2PwByVS5uCbMiogziUwthDyC3+6WVwW6LLv3xLfHTjuCvjHIInNzktHCgKQ5
ORAzI4JMPJ+GslWYHb4phowim57iaztXOoJwTdwJx4nLCgdNbOhdjsnvzqvHu7Ur
TkXWStAmzOVyyghqpZXjFaH3pO3JLF+l+/+sKAIuvtd7u+Nxe5AW0wdeRlN8NwdC
jNPElpzVmbUq4JUagEiuTDkHzsxHpFKVK7q4+63SM1N95R1NbdWhscdCb+ZAJzVc
oyi3B43njTOQ5yOf+1CceWxG1bQVs5ZufpsMljq4Ui0/1lvh+wjChP4kqKOJ2qxq
4RgqsahDYVvTH9w7jXbyLeiNdd8XM2w9U/t7y0Ff/9yi0GE44Za4rF2LN9d11TPA
mRGunUHBcnWEvgJBQl9nJEiU0Zsnvgc/ubhPgXRR4Xq37Z0j4r7g1SgEEzwxA57d
emyPxgcYxn/eR44/KJ4EBs+lVDR3veyJm+kXQ99b21/+jh5Xos1AnX5iItreGCc=
-----END CERTIFICATE-----
-----BEGIN CERTIFICATE-----
MIICGzCCAaGgAwIBAgIQQdKd0XLq7qeAwSxs6S+HUjAKBggqhkjOPQQDAzBPMQsw
CQYDVQQGEwJVUzEpMCcGA1UEChMgSW50ZXJuZXQgU2VjdXJpdHkgUmVzZWFyY2gg
R3JvdXAxFTATBgNVBAMTDElTUkcgUm9vdCBYMjAeFw0yMDA5MDQwMDAwMDBaFw00
MDA5MTcxNjAwMDBaME8xCzAJBgNVBAYTAlVTMSkwJwYDVQQKEyBJbnRlcm5ldCBT
ZWN1cml0eSBSZXNlYXJjaCBHcm91cDEVMBMGA1UEAxMMSVNSRyBSb290IFgyMHYw
EAYHKoZIzj0CAQYFK4EEACIDYgAEzZvVn4CDCuwJSvMWSj5cz3es3mcFDR0HttwW
+1qLFNvicWDEukWVEYmO6gbf9yoWHKS5xcUy4APgHoIYOIvXRdgKam7mAHf7AlF9
ItgKbppbd9/w+kHsOdx1ymgHDB/qo0IwQDAOBgNVHQ8BAf8EBAMCAQYwDwYDVR0T
AQH/BAUwAwEB/zAdBgNVHQ4EFgQUfEKWrt5LSDv6kviejM9ti6lyN5UwCgYIKoZI
zj0EAwMDaAAwZQIwe3lORlCEwkSHRhtFcP9Ymd70/aTSVaYgLXTWNLxBo1BfASdW
tL4ndQavEi51mI38AjEAi/V3bNTIZargCyzuFJ0nN6T5U6VR5CmD1/iQMVtCnwr1
/q4AaOeMSQ+2b1tbFfLn
-----END CERTIFICATE-----
)PEM";

constexpr uint16_t JSON_TIMEOUT_MS = 8000;
// Short, so an unreachable server (internet down) blocks the board briefly.
constexpr int32_t JSON_CONNECT_TIMEOUT_MS = 4000;
constexpr int32_t TURN_CONNECT_TIMEOUT_MS = 10000;
// HTTPClient::setTimeout takes a uint16_t, so 65 s is the longest wait for the
// server to transcribe, generate and synthesize a reply.
constexpr uint16_t TURN_RESPONSE_TIMEOUT_MS = 65000;
constexpr uint16_t AUDIO_DOWNLOAD_TIMEOUT_MS = 20000;
constexpr size_t MAX_REPLY_AUDIO_BYTES = 3 * 1024 * 1024;  // ~70 s at 22 kHz

// Both clients live here so they outlive the HTTPClient that uses one of them.
struct BackendRequest {
  WiFiClientSecure tlsClient;
  WiFiClient plainClient;
  HTTPClient http;
};

bool startsWith(const char* text, const char* prefix) {
  return strncmp(text, prefix, strlen(prefix)) == 0;
}

bool beginRequest(BackendRequest& request, const char* path) {
  const String url = String(BACKEND_BASE_URL) + path;

  if (backendUsesTls()) {
    request.tlsClient.setCACert(ROOT_CA);
    if (!request.http.begin(request.tlsClient, url)) {
      Serial.println("Could not initialize HTTPS request.");
      return false;
    }
    return true;
  }

#ifdef ALLOW_INSECURE_LAN_HTTP
  if (startsWith(BACKEND_BASE_URL, "http://")) {
    if (!request.http.begin(request.plainClient, url)) {
      Serial.println("Could not initialize HTTP request.");
      return false;
    }
    return true;
  }
#endif

  Serial.println(
      "Refusing BACKEND_BASE_URL: use https://, or define "
      "ALLOW_INSECURE_LAN_HTTP in secrets.h for a local http:// server.");
  return false;
}

void addDeviceAuthHeaders(HTTPClient& http) {
  http.addHeader("Authorization", String("Bearer ") + DEVICE_TOKEN);
  http.addHeader("X-Device-ID", DEVICE_ID);
}

void printTurnFailure(int statusCode, const String& body) {
  switch (statusCode) {
    case 400:
      Serial.println("400: server rejected the PCM (empty or odd byte count).");
      break;
    case 401:
      Serial.println("401: device ID or token does not match the server .env.");
      break;
    case 404:
      Serial.println("404: the conversation expired on the server.");
      break;
    case 409:
      Serial.println("409: replaced by a newer question from this device.");
      break;
    case 413:
      Serial.println("413: recording is over the 960,000-byte limit.");
      break;
    case 415:
      Serial.println("415: server expected Content-Type application/octet-stream.");
      break;
    case 422:
      Serial.println("422: no usable speech recognized. Speak louder/closer or raise gain with '+'.");
      break;
    case 503:
      Serial.println("503: assistant busy or models unavailable on the server.");
      break;
    case 504:
      Serial.println("504: server model processing timed out.");
      break;
    default:
      Serial.printf("Unexpected HTTP status %d.\n", statusCode);
      break;
  }
  if (body.length() > 0) {
    Serial.print("Server response: ");
    Serial.println(body);
  }
}

// Prints the turn result and fills `result` (fields stay empty if missing).
void printTurnSuccess(const String& body, TurnResult* result) {
  JsonDocument document;
  const DeserializationError error = deserializeJson(document, body);
  if (error) {
    Serial.printf("Could not parse turn response JSON: %s\n", error.c_str());
    Serial.println(body);
    return;
  }

  result->status = document["processing_status"] | "";
  result->sessionId = document["session_id"] | "";
  result->recognizedText = document["recognized_text"] | "";
  result->audioPath = document["audio"]["url"] | "";

  if (result->status == "no_wake_word") {
    Serial.printf("Heard \"%s\" (asleep: start with the wake word)\n",
                  result->recognizedText.c_str());
    return;
  }
  if (result->status == "wake_word_only") {
    Serial.println("Heard the wake word.");
    return;
  }
  Serial.println("----------------------------------------");
  Serial.printf("You said:   \"%s\"\n", result->recognizedText.c_str());
  Serial.printf("Assistant:  %s\n", document["assistant_text"] | "");
  Serial.println("----------------------------------------");
}

const char* wakeWordHeader(WakeWord wakeWord) {
  switch (wakeWord) {
    case WakeWord::Required: return "required";
    case WakeWord::Optional: return "optional";
    default: return nullptr;
  }
}

struct WavInfo {
  size_t dataOffset;
  size_t dataBytes;
  uint32_t sampleRateHz;
};

uint32_t readLe32(const uint8_t* p) {
  return p[0] | (p[1] << 8) | (p[2] << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

uint16_t readLe16(const uint8_t* p) {
  return p[0] | (p[1] << 8);
}

// Accepts uncompressed mono 16-bit WAV, the format the server's Piper output uses.
bool parseWav(const uint8_t* wav, size_t size, WavInfo* info) {
  if (size < 12 || memcmp(wav, "RIFF", 4) != 0 || memcmp(wav + 8, "WAVE", 4) != 0) {
    Serial.println("Reply audio is not a WAV file.");
    return false;
  }

  bool formatOk = false;
  size_t offset = 12;
  while (offset + 8 <= size) {
    const uint8_t* chunk = wav + offset;
    const size_t chunkSize = readLe32(chunk + 4);
    const size_t body = offset + 8;
    if (memcmp(chunk, "fmt ", 4) == 0 && body + 16 <= size) {
      const uint16_t format = readLe16(wav + body);
      const uint16_t channels = readLe16(wav + body + 2);
      const uint16_t bits = readLe16(wav + body + 14);
      info->sampleRateHz = readLe32(wav + body + 4);
      formatOk = format == 1 && channels == 1 && bits == 16;
      if (!formatOk) {
        Serial.printf("Unsupported WAV format: format=%u channels=%u bits=%u\n", format, channels, bits);
        return false;
      }
    } else if (memcmp(chunk, "data", 4) == 0) {
      if (!formatOk) {
        Serial.println("WAV data chunk before fmt chunk.");
        return false;
      }
      info->dataOffset = body;
      // Streaming writers sometimes leave the size unset; trust the file length.
      info->dataBytes = min(chunkSize, size - body) & ~static_cast<size_t>(1);
      return true;
    }
    offset = body + chunkSize + (chunkSize & 1);
  }
  Serial.println("WAV file has no audio data.");
  return false;
}

// Reads the response body into a new PSRAM buffer; the caller frees it.
uint8_t* downloadBody(HTTPClient& http, size_t* length) {
  const int declared = http.getSize();
  if (declared > static_cast<int>(MAX_REPLY_AUDIO_BYTES)) {
    Serial.printf("Reply audio too large (%d bytes).\n", declared);
    return nullptr;
  }
  const size_t capacity = declared > 0 ? declared : MAX_REPLY_AUDIO_BYTES;
  uint8_t* buffer = static_cast<uint8_t*>(ps_malloc(capacity));
  if (buffer == nullptr) {
    Serial.println("Could not allocate the reply audio buffer in PSRAM.");
    return nullptr;
  }

  NetworkClient* stream = http.getStreamPtr();
  size_t received = 0;
  unsigned long lastData = millis();
  while (received < capacity && millis() - lastData < AUDIO_DOWNLOAD_TIMEOUT_MS) {
    const size_t available = stream->available();
    if (available > 0) {
      received += stream->readBytes(buffer + received, min(available, capacity - received));
      lastData = millis();
    } else if (declared <= 0 && !http.connected()) {
      break;  // length unknown: the server closed the connection at the end
    } else {
      delay(1);
    }
  }

  if (declared > 0 && received != static_cast<size_t>(declared)) {
    Serial.printf("Reply audio download incomplete (%u of %d bytes).\n",
                  static_cast<unsigned>(received), declared);
    free(buffer);
    return nullptr;
  }
  *length = received;
  return buffer;
}

}  // namespace

bool backendUsesTls() {
  return startsWith(BACKEND_BASE_URL, "https://");
}

int postJson(const char* path, const String& payload) {
  BackendRequest request;
  if (!beginRequest(request, path)) {
    return -1;
  }

  HTTPClient& http = request.http;
  http.setConnectTimeout(JSON_CONNECT_TIMEOUT_MS);
  http.setTimeout(JSON_TIMEOUT_MS);
  http.addHeader("Authorization", String("Bearer ") + DEVICE_TOKEN);
  http.addHeader("Content-Type", "application/json");

  const int statusCode = http.POST(payload);
  if (statusCode == 200) {
    Serial.printf("POST %s -> 200 OK\n", path);
  } else if (statusCode > 0) {
    Serial.printf("POST %s -> HTTP %d: %s\n", path, statusCode, http.getString().c_str());
  } else {
    Serial.printf("HTTP request failed: %s\n",
                  http.errorToString(statusCode).c_str());
  }

  http.end();
  return statusCode;
}

int postAssistantTurn(const int16_t* pcm, size_t bytes, TurnResult* result,
                      WakeWord wakeWord, const String& sessionId) {
  TurnResult ignored;
  if (result == nullptr) {
    result = &ignored;
  }
  *result = TurnResult{};
  BackendRequest request;
  if (!beginRequest(request, "/api/v1/assistant/turn")) {
    return -1;
  }

  HTTPClient& http = request.http;
  http.setConnectTimeout(TURN_CONNECT_TIMEOUT_MS);
  http.setTimeout(TURN_RESPONSE_TIMEOUT_MS);
  addDeviceAuthHeaders(http);
  http.addHeader("Content-Type", "application/octet-stream");
  if (const char* mode = wakeWordHeader(wakeWord)) {
    http.addHeader("X-Wake-Word", mode);
  }
  if (sessionId.length() > 0) {
    http.addHeader("X-Session-ID", sessionId);
  }

  Serial.printf("Uploading %u bytes to /api/v1/assistant/turn...\n",
                static_cast<unsigned>(bytes));
  const unsigned long startedAt = millis();
  // HTTPClient::POST takes a non-const pointer but only reads the payload.
  const int statusCode =
      http.POST(reinterpret_cast<uint8_t*>(const_cast<int16_t*>(pcm)), bytes);
  const unsigned long elapsedMs = millis() - startedAt;

  if (statusCode <= 0) {
    Serial.printf("Turn upload failed after %lu ms: %s\n", elapsedMs,
                  http.errorToString(statusCode).c_str());
    http.end();
    return statusCode;
  }

  const String body = http.getString();
  Serial.printf("Turn HTTP status %d after %lu ms\n", statusCode, elapsedMs);
  if (statusCode == HTTP_CODE_OK) {
    printTurnSuccess(body, result);
  } else {
    printTurnFailure(statusCode, body);
  }

  http.end();
  return statusCode;
}

bool playReplyAudio(const String& path, StopCheck shouldStop, void (*onPlaybackStart)()) {
  if (!path.startsWith("/api/v1/assistant/turns/")) {
    Serial.println("Playback failed: not an assistant audio path.");
    return false;
  }

  BackendRequest request;
  if (!beginRequest(request, path.c_str())) {
    Serial.println("Playback failed: could not start the download.");
    return false;
  }
  HTTPClient& http = request.http;
  http.setTimeout(AUDIO_DOWNLOAD_TIMEOUT_MS);
  addDeviceAuthHeaders(http);

  Serial.println("Downloading reply audio...");
  const unsigned long startedAt = millis();
  const int statusCode = http.GET();
  if (statusCode != HTTP_CODE_OK) {
    Serial.printf("Playback failed: audio download HTTP %d%s\n", statusCode,
                  statusCode == 404 ? " (expired, or requested with a different device ID)" : "");
    http.end();
    return false;
  }

  size_t length = 0;
  uint8_t* wav = downloadBody(http, &length);
  http.end();
  if (wav == nullptr) {
    Serial.println("Playback failed: download error.");
    return false;
  }

  WavInfo info{};
  bool ok = parseWav(wav, length, &info);
  if (ok) {
    const size_t samples = info.dataBytes / sizeof(int16_t);
    Serial.printf("Playing reply: %.1f s at %lu Hz (downloaded %u bytes in %lu ms)\n",
                  static_cast<float>(samples) / info.sampleRateHz,
                  static_cast<unsigned long>(info.sampleRateHz), static_cast<unsigned>(length),
                  millis() - startedAt);
    if (onPlaybackStart != nullptr) {
      onPlaybackStart();
    }
    const PlayResult result = speakerPlay(reinterpret_cast<const int16_t*>(wav + info.dataOffset),
                                          samples, info.sampleRateHz, shouldStop);
    free(wav);
    if (result == PlayResult::Stopped) {
      Serial.println("Playback stopped.");
      return true;
    }
    ok = result == PlayResult::Done;
  } else {
    free(wav);
  }
  Serial.println(ok ? "Playback done." : "Playback failed: could not play the audio.");
  return ok;
}
