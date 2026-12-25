#include "backend.h"

#include <ArduinoJson.h>
#include <HTTPClient.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <freertos/semphr.h>

#include "adpcm.h"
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
constexpr size_t MAX_REPLY_AUDIO_BYTES = 3 * 1024 * 1024;  // ~70 s at 22 kHz PCM
// Nginx closes an idle kept-alive connection after 75 s; one idle this long is
// dropped before use rather than risk a dead socket. The heartbeat (every
// 30 s) keeps it in use.
constexpr unsigned long CONNECTION_IDLE_MAX_MS = 60000;
// Playback starts once this much reply audio is buffered (or all of it), and
// after an underrun waits for half of it again. The link to the VPS is only a
// little faster than the 8 KB/s of 16 kHz ADPCM.
constexpr uint32_t PLAYBACK_BUFFER_MS = 1000;
constexpr size_t SILENCE_SAMPLES = 512;  // 32 ms at 16 kHz

// One connection, kept open between requests (HTTP keep-alive), so each
// request does not pay for a new TLS handshake over the slow link.
WiFiClientSecure tlsClient;
WiFiClient plainClient;
HTTPClient http;
bool tlsConfigured = false;
unsigned long connectionUsedAt = 0;
// Cleared when the server answers 415 to ADPCM (an older server version).
bool serverTakesAdpcm = true;

// The main loop (questions, replies) and the network task (heartbeats) share
// the connection; one request at a time.
SemaphoreHandle_t connectionLock = nullptr;
StaticSemaphore_t connectionLockBuffer;

class ConnectionGuard {
 public:
  explicit ConnectionGuard(TickType_t wait)
      : held_(connectionLock != nullptr && xSemaphoreTake(connectionLock, wait) == pdTRUE) {}
  ~ConnectionGuard() {
    if (held_) {
      xSemaphoreGive(connectionLock);
    }
  }
  bool held() const { return held_; }

 private:
  bool held_;
};

bool startsWith(const char* text, const char* prefix) {
  return strncmp(text, prefix, strlen(prefix)) == 0;
}

NetworkClient& activeClient() {
  if (backendUsesTls()) {
    return tlsClient;
  }
  return plainClient;
}

void dropConnection() {
  http.end();
  tlsClient.stop();
  plainClient.stop();
}

// Starts a request on the kept connection (or a new one). Returns whether the
// connection was already open, through *reused.
bool beginRequest(const char* path, bool* reused = nullptr) {
  const String url = String(BACKEND_BASE_URL) + path;
  if (activeClient().connected() && millis() - connectionUsedAt >= CONNECTION_IDLE_MAX_MS) {
    dropConnection();
  }
  if (reused != nullptr) {
    *reused = activeClient().connected();
  }
  http.setReuse(true);

  if (backendUsesTls()) {
    if (!tlsConfigured) {
      tlsClient.setCACert(ROOT_CA);
      tlsConfigured = true;
    }
    if (!http.begin(tlsClient, url)) {
      Serial.println("Could not initialize HTTPS request.");
      return false;
    }
    return true;
  }

#ifdef ALLOW_INSECURE_LAN_HTTP
  if (startsWith(BACKEND_BASE_URL, "http://")) {
    if (!http.begin(plainClient, url)) {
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

// Ends a request whose response was read completely; the connection stays
// open for the next one if the server allows it.
void finishRequest() {
  http.end();
  connectionUsedAt = millis();
}

// A kept connection the server had already closed fails like this before any
// response; the request is then sent again on a new connection.
bool isStaleConnectionError(int statusCode) {
  return statusCode == HTTPC_ERROR_SEND_HEADER_FAILED ||
         statusCode == HTTPC_ERROR_SEND_PAYLOAD_FAILED ||
         statusCode == HTTPC_ERROR_NOT_CONNECTED || statusCode == HTTPC_ERROR_CONNECTION_LOST;
}

void addDeviceAuthHeaders() {
  http.addHeader("Authorization", String("Bearer ") + DEVICE_TOKEN);
  http.addHeader("X-Device-ID", DEVICE_ID);
}

void printTurnFailure(int statusCode, const String& body) {
  switch (statusCode) {
    case 400:
      Serial.println("400: server rejected the audio (empty, odd byte count or bad ADPCM).");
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
      Serial.println("415: server did not accept the audio's Content-Type.");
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

uint32_t readLe32(const uint8_t* p) {
  return p[0] | (p[1] << 8) | (p[2] << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

uint16_t readLe16(const uint8_t* p) {
  return p[0] | (p[1] << 8);
}

// Reads exactly `count` bytes (or discards them when `out` is null).
bool readExact(NetworkClient* stream, uint8_t* out, size_t count) {
  uint8_t scratch[64];
  unsigned long lastData = millis();
  while (count > 0) {
    if (millis() - lastData >= AUDIO_DOWNLOAD_TIMEOUT_MS) {
      return false;
    }
    const size_t available = stream->available();
    if (available == 0) {
      if (!stream->connected()) {
        return false;
      }
      delay(1);
      continue;
    }
    const size_t wanted = min(count, out == nullptr ? sizeof(scratch) : count);
    const size_t got = stream->readBytes(out == nullptr ? scratch : out, min(available, wanted));
    if (out != nullptr) {
      out += got;
    }
    count -= got;
    lastData = millis();
  }
  return true;
}

struct ReplyFormat {
  bool adpcm;
  uint32_t sampleRateHz;
  size_t dataBytes;
};

// Reads the WAV header from the stream, up to the start of the audio data.
// Accepts mono 16-bit PCM and mono IMA ADPCM with 256-byte blocks.
bool readWavHeader(NetworkClient* stream, size_t bodyBytes, ReplyFormat* format) {
  uint8_t header[40];
  size_t consumed = 12;
  if (!readExact(stream, header, 12) || memcmp(header, "RIFF", 4) != 0 ||
      memcmp(header + 8, "WAVE", 4) != 0) {
    Serial.println("Reply audio is not a WAV file.");
    return false;
  }
  bool formatOk = false;
  while (true) {
    if (!readExact(stream, header, 8)) {
      Serial.println("Reply audio ended before its data.");
      return false;
    }
    consumed += 8;
    const size_t chunkSize = readLe32(header + 4);
    const size_t padded = chunkSize + (chunkSize & 1);
    if (memcmp(header, "data", 4) == 0) {
      if (!formatOk) {
        Serial.println("WAV data chunk before fmt chunk.");
        return false;
      }
      format->dataBytes = min(chunkSize, bodyBytes > consumed ? bodyBytes - consumed : 0);
      return format->dataBytes > 0;
    }
    if (memcmp(header, "fmt ", 4) == 0 && chunkSize >= 16 && chunkSize <= sizeof(header)) {
      if (!readExact(stream, header, padded)) {
        return false;
      }
      consumed += padded;
      const uint16_t tag = readLe16(header);
      const uint16_t channels = readLe16(header + 2);
      const uint16_t blockAlign = readLe16(header + 12);
      const uint16_t bits = readLe16(header + 14);
      format->sampleRateHz = readLe32(header + 4);
      format->adpcm = tag == 0x11;
      formatOk = channels == 1 && ((tag == 1 && bits == 16) ||
                                   (tag == 0x11 && blockAlign == ADPCM_BLOCK_BYTES && bits == 4));
      if (!formatOk) {
        Serial.printf("Unsupported WAV format: format=%u channels=%u bits=%u block=%u\n", tag,
                      channels, bits, blockAlign);
        return false;
      }
      continue;
    }
    if (!readExact(stream, nullptr, padded)) {
      return false;
    }
    consumed += padded;
  }
}

}  // namespace

bool backendUsesTls() {
  return startsWith(BACKEND_BASE_URL, "https://");
}

void backendBegin() {
  if (connectionLock == nullptr) {
    connectionLock = xSemaphoreCreateMutexStatic(&connectionLockBuffer);
  }
}

bool backendConnected() {
  ConnectionGuard guard(0);
  return guard.held() && activeClient().connected();
}

int postJson(const char* path, const String& payload, bool waitForConnection, String* response,
             bool quiet) {
  ConnectionGuard guard(waitForConnection ? portMAX_DELAY : 0);
  if (!guard.held()) {
    return BACKEND_BUSY;
  }
  int statusCode = 0;
  const unsigned long startedAt = millis();
  bool reusedAny = false;
  for (int attempt = 0; attempt < 2; ++attempt) {
    bool reused = false;
    if (!beginRequest(path, &reused)) {
      return -1;
    }
    http.setConnectTimeout(JSON_CONNECT_TIMEOUT_MS);
    http.setTimeout(JSON_TIMEOUT_MS);
    http.addHeader("Authorization", String("Bearer ") + DEVICE_TOKEN);
    http.addHeader("Content-Type", "application/json");
    reusedAny = reused;
    statusCode = http.POST(payload);
    if (statusCode < 0 && reused && isStaleConnectionError(statusCode)) {
      dropConnection();
      continue;
    }
    break;
  }

  if (statusCode == 200) {
    String body = http.getString();  // read it all, so the connection can be reused
    if (!quiet) {
      Serial.printf("POST %s -> 200 OK (%lu ms, %s connection)\n", path, millis() - startedAt,
                    reusedAny ? "kept" : "new");
    }
    if (response != nullptr) {
      *response = body;
    }
    finishRequest();
  } else if (statusCode > 0) {
    Serial.printf("POST %s -> HTTP %d: %s\n", path, statusCode, http.getString().c_str());
    finishRequest();
  } else {
    Serial.printf("HTTP request failed after %lu ms: %s\n", millis() - startedAt,
                  http.errorToString(statusCode).c_str());
    dropConnection();
  }
  return statusCode;
}

namespace {

int sendTurn(const uint8_t* body, size_t bytes, bool adpcm, TurnResult* result, WakeWord wakeWord,
             const String& sessionId) {
  int statusCode = 0;
  unsigned long elapsedMs = 0;
  for (int attempt = 0; attempt < 2; ++attempt) {
    bool reused = false;
    if (!beginRequest("/api/v1/assistant/turn", &reused)) {
      return -1;
    }
    http.setConnectTimeout(TURN_CONNECT_TIMEOUT_MS);
    http.setTimeout(TURN_RESPONSE_TIMEOUT_MS);
    addDeviceAuthHeaders();
    http.addHeader("Content-Type", adpcm ? "audio/x-ima-adpcm" : "application/octet-stream");
    if (adpcm) {
      http.addHeader("X-Reply-Audio", "ima-adpcm");
    }
    if (const char* mode = wakeWordHeader(wakeWord)) {
      http.addHeader("X-Wake-Word", mode);
    }
    if (sessionId.length() > 0) {
      http.addHeader("X-Session-ID", sessionId);
    }

    Serial.printf("Uploading %u bytes (%s) to /api/v1/assistant/turn...\n",
                  static_cast<unsigned>(bytes), adpcm ? "ADPCM" : "PCM");
    const unsigned long startedAt = millis();
    // HTTPClient::POST takes a non-const pointer but only reads the payload.
    statusCode = http.POST(const_cast<uint8_t*>(body), bytes);
    elapsedMs = millis() - startedAt;
    if (statusCode < 0 && reused && isStaleConnectionError(statusCode)) {
      Serial.println("The kept connection was closed; reconnecting.");
      dropConnection();
      continue;
    }
    break;
  }

  if (statusCode <= 0) {
    Serial.printf("Turn upload failed after %lu ms: %s\n", elapsedMs,
                  http.errorToString(statusCode).c_str());
    dropConnection();
    return statusCode;
  }

  const String response = http.getString();
  finishRequest();
  Serial.printf("Turn HTTP status %d after %lu ms\n", statusCode, elapsedMs);
  if (statusCode == HTTP_CODE_OK) {
    printTurnSuccess(response, result);
  } else if (!(statusCode == 415 && adpcm)) {
    printTurnFailure(statusCode, response);
  }
  return statusCode;
}

}  // namespace

int postAssistantTurn(const int16_t* pcm, size_t bytes, TurnResult* result,
                      WakeWord wakeWord, const String& sessionId) {
  ConnectionGuard guard(portMAX_DELAY);
  TurnResult ignored;
  if (result == nullptr) {
    result = &ignored;
  }
  *result = TurnResult{};

  const size_t samples = bytes / sizeof(int16_t);
  uint8_t* encoded = nullptr;
  size_t encodedBytes = 0;
  if (serverTakesAdpcm) {
    encoded = static_cast<uint8_t*>(ps_malloc(adpcmEncodedSize(samples)));
    if (encoded != nullptr) {
      encodedBytes = adpcmEncode(pcm, samples, encoded);
    }
  }

  int statusCode;
  if (encoded != nullptr) {
    statusCode = sendTurn(encoded, encodedBytes, true, result, wakeWord, sessionId);
    free(encoded);
    if (statusCode != 415) {
      return statusCode;
    }
    serverTakesAdpcm = false;
    Serial.println("The server does not take ADPCM (older version); sending PCM from now on.");
  }
  return sendTurn(reinterpret_cast<const uint8_t*>(pcm), bytes, false, result, wakeWord,
                  sessionId);
}

bool playReplyAudio(const String& path, StopCheck shouldStop, void (*onPlaybackStart)()) {
  if (!path.startsWith("/api/v1/assistant/turns/")) {
    Serial.println("Playback failed: not an assistant audio path.");
    return false;
  }
  ConnectionGuard guard(portMAX_DELAY);

  int statusCode = 0;
  for (int attempt = 0; attempt < 2; ++attempt) {
    bool reused = false;
    if (!beginRequest(path.c_str(), &reused)) {
      Serial.println("Playback failed: could not start the download.");
      return false;
    }
    http.setTimeout(AUDIO_DOWNLOAD_TIMEOUT_MS);
    addDeviceAuthHeaders();
    statusCode = http.GET();
    if (statusCode < 0 && reused && isStaleConnectionError(statusCode)) {
      dropConnection();
      continue;
    }
    break;
  }
  const unsigned long startedAt = millis();
  if (statusCode != HTTP_CODE_OK) {
    Serial.printf("Playback failed: audio download HTTP %d%s\n", statusCode,
                  statusCode == 404 ? " (expired, or requested with a different device ID)" : "");
    dropConnection();
    return false;
  }

  const int declared = http.getSize();
  NetworkClient* stream = http.getStreamPtr();
  ReplyFormat format{};
  if (declared <= 0 || declared > static_cast<int>(MAX_REPLY_AUDIO_BYTES) ||
      !readWavHeader(stream, declared, &format)) {
    Serial.printf("Playback failed: unusable reply audio (%d bytes).\n", declared);
    dropConnection();
    return false;
  }
  uint8_t* audio = static_cast<uint8_t*>(ps_malloc(format.dataBytes));
  if (audio == nullptr) {
    Serial.println("Playback failed: no PSRAM for the reply audio.");
    dropConnection();
    return false;
  }

  // Bytes per decoded block: one ADPCM block, or as many PCM bytes.
  const size_t unitBytes = format.adpcm ? ADPCM_BLOCK_BYTES : ADPCM_SAMPLES_PER_BLOCK * 2;
  const size_t bytesPerSecond = format.adpcm ? format.sampleRateHz / 2 : format.sampleRateHz * 2;
  const size_t bufferBytes = bytesPerSecond * PLAYBACK_BUFFER_MS / 1000;
  int16_t samples[ADPCM_SAMPLES_PER_BLOCK + 1];

  size_t received = 0;
  size_t played = 0;
  bool playing = false;
  bool rebuffering = false;
  bool stopped = false;
  bool failed = false;
  unsigned underruns = 0;
  unsigned long firstSoundAt = 0;
  unsigned long downloadedAt = 0;
  unsigned long lastData = millis();

  while (played < format.dataBytes) {
    // Take whatever the network has; the amplifier write below paces the loop.
    const size_t available = stream->available();
    if (available > 0 && received < format.dataBytes) {
      received += stream->readBytes(audio + received, min(available, format.dataBytes - received));
      lastData = millis();
    } else if (received < format.dataBytes &&
               (!stream->connected() || millis() - lastData >= AUDIO_DOWNLOAD_TIMEOUT_MS)) {
      Serial.printf("Playback failed: download stopped at %u of %u bytes.\n",
                    static_cast<unsigned>(received), static_cast<unsigned>(format.dataBytes));
      failed = true;
      break;
    }

    const bool complete = received == format.dataBytes;
    if (complete && downloadedAt == 0) {
      downloadedAt = millis();
    }
    const size_t buffered = received - played;
    if (!playing) {
      if (buffered < bufferBytes && !complete) {
        delay(2);
        continue;
      }
      if (!speakerStreamBegin(format.sampleRateHz)) {
        failed = true;
        break;
      }
      playing = true;
      firstSoundAt = millis();
      if (onPlaybackStart != nullptr) {
        onPlaybackStart();
      }
    }
    if (shouldStop != nullptr && shouldStop()) {
      stopped = true;
      break;
    }

    if (rebuffering && (buffered >= bufferBytes / 2 || complete)) {
      rebuffering = false;
    }
    if (!rebuffering && (buffered >= unitBytes || (complete && buffered > 0))) {
      const size_t bytes = min(unitBytes, buffered);
      size_t count;
      if (format.adpcm) {
        count = adpcmDecodeBlock(audio + played, bytes, samples);
      } else {
        count = bytes / 2;
        memcpy(samples, audio + played, count * 2);
      }
      played += bytes;
      if (count > 0 && !speakerStreamWrite(samples, count)) {
        failed = true;
        break;
      }
    } else {
      if (!rebuffering) {
        rebuffering = true;
        ++underruns;
      }
      speakerStreamWrite(nullptr, SILENCE_SAMPLES);
    }
  }
  if (playing) {
    speakerStreamEnd();
  }
  free(audio);

  if (stopped || failed || received < format.dataBytes) {
    dropConnection();  // the rest of the response is still on its way
  } else {
    finishRequest();
  }

  const unsigned long elapsedMs = (downloadedAt != 0 ? downloadedAt : millis()) - startedAt;
  Serial.printf(
      "Reply audio: %u bytes %s at %lu Hz, first sound after %lu ms, %.1f KB/s, %u underruns\n",
      static_cast<unsigned>(format.dataBytes), format.adpcm ? "ADPCM" : "PCM",
      static_cast<unsigned long>(format.sampleRateHz),
      playing ? firstSoundAt - startedAt : 0UL,
      elapsedMs > 0 ? received / 1.024f / elapsedMs : 0.0f, underruns);
  if (stopped) {
    Serial.println("Playback stopped.");
    return true;
  }
  Serial.println(failed ? "Playback failed: could not play the audio." : "Playback done.");
  return !failed;
}
