#include "backend.h"

#include <ArduinoJson.h>
#include <HTTPClient.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>

#include "secrets.h"

namespace {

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
)PEM";

constexpr uint16_t JSON_TIMEOUT_MS = 8000;
constexpr int32_t TURN_CONNECT_TIMEOUT_MS = 10000;
// HTTPClient::setTimeout takes a uint16_t, so 65 s is the longest wait for the
// server to transcribe, generate and synthesize a reply.
constexpr uint16_t TURN_RESPONSE_TIMEOUT_MS = 65000;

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

void printTurnSuccess(const String& body) {
  JsonDocument document;
  const DeserializationError error = deserializeJson(document, body);
  if (error) {
    Serial.printf("Could not parse turn response JSON: %s\n", error.c_str());
    Serial.println(body);
    return;
  }

  Serial.print("Recognized text: ");
  Serial.println(document["recognized_text"].as<const char*>());
  Serial.print("Assistant text:  ");
  Serial.println(document["assistant_text"].as<const char*>());
  Serial.print("Session ID:      ");
  Serial.println(document["session_id"].as<const char*>());
  Serial.printf("Reply audio:     %s (%d Hz, not played until Stage 6)\n",
                document["audio"]["url"].as<const char*>(),
                document["audio"]["sample_rate_hz"].as<int>());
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
  http.setTimeout(JSON_TIMEOUT_MS);
  http.addHeader("Authorization", String("Bearer ") + DEVICE_TOKEN);
  http.addHeader("Content-Type", "application/json");

  const int statusCode = http.POST(payload);
  Serial.printf("HTTP status code: %d\n", statusCode);
  if (statusCode > 0) {
    Serial.println("Server JSON response:");
    Serial.println(http.getString());
  } else {
    Serial.printf("HTTP request failed: %s\n",
                  http.errorToString(statusCode).c_str());
  }

  http.end();
  return statusCode;
}

int postAssistantTurn(const int16_t* pcm, size_t bytes) {
  BackendRequest request;
  if (!beginRequest(request, "/api/v1/assistant/turn")) {
    return -1;
  }

  HTTPClient& http = request.http;
  http.setConnectTimeout(TURN_CONNECT_TIMEOUT_MS);
  http.setTimeout(TURN_RESPONSE_TIMEOUT_MS);
  addDeviceAuthHeaders(http);
  http.addHeader("Content-Type", "application/octet-stream");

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
    printTurnSuccess(body);
  } else {
    printTurnFailure(statusCode, body);
  }

  http.end();
  return statusCode;
}
