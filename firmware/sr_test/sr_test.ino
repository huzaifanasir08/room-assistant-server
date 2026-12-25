// On-board speech test: "Alexa" wake word + offline light commands (ESP-SR).
//
// No Wi-Fi, no server. Say "Alexa", then within ~6 s a command:
//   "turn on the light" / "switch on the light" / "lights on" / "light on"
//   "turn off the light" / "switch off the light" / "lights off" / "light off"
//   "go to sleep"
// It prints WAKE WORD and COMMAND lines. Nothing is switched; this only tests
// recognition.
//
// Needs the speech models flashed once (see README, "On-board speech"):
//   python firmware/tools/build_srmodels.py
// Arduino IDE: Tools > Partition Scheme > "ESP SR 16M (3MB APP/6MB SPIFFS/3.9MB MODEL)",
// PSRAM "OPI PSRAM", USB CDC On Boot "Enabled".
//
// Mic wiring (same as the main firmware): INMP441 SCK->GPIO4, WS->GPIO5,
// SD->GPIO6, L/R->GND, VDD->3V3.
// Keys: + / - mic gain, h help.

#include <Arduino.h>
#include <ESP_I2S.h>
#include <ESP_SR.h>
#include <esp32-hal-sr.h>
#include <math.h>

constexpr int8_t PIN_SCK = 4;
constexpr int8_t PIN_WS = 5;
constexpr int8_t PIN_SD = 6;
constexpr uint32_t SAMPLE_RATE_HZ = 16000;
constexpr size_t MAX_FRAMES = 1024;
constexpr float DC_BLOCK_POLE = 0.995f;

enum Command { CMD_LIGHT_ON, CMD_LIGHT_OFF, CMD_SLEEP };
const char* const COMMAND_NAMES[] = {"LIGHT ON", "LIGHT OFF", "GO TO SLEEP"};

const sr_cmd_t COMMANDS[] = {
    {CMD_LIGHT_ON, "turn on the light"},   {CMD_LIGHT_ON, "switch on the light"},
    {CMD_LIGHT_ON, "lights on"},           {CMD_LIGHT_ON, "light on"},
    {CMD_LIGHT_OFF, "turn off the light"}, {CMD_LIGHT_OFF, "switch off the light"},
    {CMD_LIGHT_OFF, "lights off"},         {CMD_LIGHT_OFF, "light off"},
    {CMD_SLEEP, "go to sleep"},
};

I2SClass i2s;
volatile int shift = 14;  // same default gain as the main firmware
int32_t raw[MAX_FRAMES];
float dcIn = 0.0f;
float dcOut = 0.0f;
// Level of the audio fed to the recognizer, printed every few seconds.
volatile double sumSquares = 0.0;
volatile uint32_t levelSamples = 0;

int16_t convert(int32_t frame) {
  const float input = static_cast<float>(frame >> shift);
  const float output = input - dcIn + DC_BLOCK_POLE * dcOut;
  dcIn = input;
  dcOut = output;
  return static_cast<int16_t>(constrain(lrintf(output), -32768L, 32767L));
}

// ESP-SR's feed task asks for `len` bytes of 16 kHz mono int16 audio.
esp_err_t fillAudio(void*, void* out, size_t len, size_t* bytesRead, uint32_t) {
  int16_t* samples = static_cast<int16_t*>(out);
  const size_t wanted = len / sizeof(int16_t);
  size_t filled = 0;
  while (filled < wanted) {
    const size_t frames = min(wanted - filled, MAX_FRAMES);
    const size_t got = i2s.readBytes(reinterpret_cast<char*>(raw), frames * sizeof(int32_t)) /
                       sizeof(int32_t);
    if (got == 0) {
      *bytesRead = filled * sizeof(int16_t);
      return ESP_FAIL;
    }
    double squares = 0.0;
    for (size_t i = 0; i < got; ++i) {
      const int16_t sample = convert(raw[i]);
      samples[filled + i] = sample;
      squares += static_cast<double>(sample) * sample;
    }
    sumSquares += squares;
    levelSamples += got;
    filled += got;
  }
  *bytesRead = len;
  return ESP_OK;
}

void onSpeechEvent(void*, sr_event_t event, int commandId, int) {
  switch (event) {
    case SR_EVENT_WAKEWORD:
      Serial.println(">>> WAKE WORD: Alexa. Say a command within ~6 s.");
      sr_set_mode(SR_MODE_COMMAND);
      break;
    case SR_EVENT_COMMAND:
      Serial.printf(">>> COMMAND: %s\n",
                    commandId >= 0 && commandId <= CMD_SLEEP ? COMMAND_NAMES[commandId] : "?");
      sr_set_mode(SR_MODE_WAKEWORD);
      break;
    case SR_EVENT_TIMEOUT:
      Serial.println(">>> no command heard; listening for \"Alexa\" again.");
      sr_set_mode(SR_MODE_WAKEWORD);
      break;
    default:
      break;
  }
}

void printHelp() {
  Serial.println("Say \"Alexa\", then a command: turn on/off the light, lights on/off, go to sleep.");
  Serial.println("Keys: + more gain, - less gain, h help.");
}

void setup() {
  Serial.begin(115200);
  delay(1500);
  Serial.println("\nOn-board speech test (ESP-SR: wn9_alexa + mn7_en)");
  Serial.printf("PSRAM: %s, free heap %u, free PSRAM %u\n", psramFound() ? "found" : "NOT FOUND",
                static_cast<unsigned>(ESP.getFreeHeap()), static_cast<unsigned>(ESP.getFreePsram()));

  i2s.setPins(PIN_SCK, PIN_WS, -1, PIN_SD);
  i2s.setTimeout(1000);
  if (!i2s.begin(I2S_MODE_STD, SAMPLE_RATE_HZ, I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_MONO,
                 I2S_STD_SLOT_LEFT)) {
    Serial.println("Microphone I2S init failed.");
    return;
  }

  const esp_err_t result =
      sr_start(fillAudio, nullptr, SR_CHANNELS_MONO, SR_MODE_WAKEWORD, "M", COMMANDS,
               sizeof(COMMANDS) / sizeof(COMMANDS[0]), onSpeechEvent, nullptr);
  if (result != ESP_OK) {
    Serial.printf("Speech recognition failed to start (%s). Are the models flashed and the "
                  "partition scheme \"ESP SR 16M\"?\n", esp_err_to_name(result));
    return;
  }
  Serial.printf("Ready. Free heap %u, free PSRAM %u\n", static_cast<unsigned>(ESP.getFreeHeap()),
                static_cast<unsigned>(ESP.getFreePsram()));
  printHelp();
}

void loop() {
  while (Serial.available() > 0) {
    const char key = static_cast<char>(Serial.read());
    if (key == '+' || key == '-') {
      shift = constrain(shift + (key == '+' ? -1 : 1), 8, 18);
      Serial.printf("Mic shift now %d (lower = louder).\n", shift);
    } else if (key == 'h') {
      printHelp();
    }
  }

  static unsigned long lastLevel = 0;
  if (millis() - lastLevel >= 5000) {
    lastLevel = millis();
    const uint32_t count = levelSamples;
    const double rms = count ? sqrt(sumSquares / count) : 0.0;
    sumSquares = 0.0;
    levelSamples = 0;
    Serial.printf("[level %.1f dBFS over the last 5 s]\n",
                  rms > 0 ? 20.0 * log10(rms / 32768.0) : -120.0);
  }
  delay(20);
}
