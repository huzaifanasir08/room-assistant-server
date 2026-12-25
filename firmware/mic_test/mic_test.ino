// INMP441 microphone test for the ESP32-S3: no Wi-Fi, no server, no relays.
//
// Wiring (INMP441 -> ESP32-S3):
//   VDD -> 3V3      GND -> GND
//   SD  -> GPIO6    SCK -> GPIO4    WS -> GPIO5
//   L/R -> GND      (the mic then sends on the LEFT channel)
//
// Arduino IDE: board "ESP32S3 Dev Module", USB CDC On Boot "Enabled".
// Open the Serial Monitor at 115200 baud. Twice a second it prints the level
// on both channels with a verdict; talk or clap near the mic and the LEFT bar
// should jump. Keys: p = swap the SCK/WS pins, r = print raw samples.

#include <Arduino.h>
#include <ESP_I2S.h>

constexpr int PIN_SCK = 4;
constexpr int PIN_WS = 5;
constexpr int PIN_SD = 6;
constexpr uint32_t SAMPLE_RATE = 16000;
constexpr uint32_t REPORT_MS = 500;
constexpr size_t FRAMES_PER_READ = 256;

I2SClass i2s;
int32_t buffer[FRAMES_PER_READ * 2];  // interleaved left, right
bool pinsSwapped = false;

struct Channel {
  double sumSquares = 0;
  int32_t peak = 0;
  int32_t first = 0;
  bool allSame = true;
  bool onlyTiny = true;  // every 24-bit value is -1, 0 or +1: nothing drives SD
  uint32_t count = 0;

  void add(int32_t raw) {
    if (count == 0) {
      first = raw;
    } else if (raw != first) {
      allSame = false;
    }
    const int32_t value = raw >> 8;  // INMP441: 24-bit sample, left-justified
    if (value > 1 || value < -1) {
      onlyTiny = false;
    }
    const int32_t magnitude = value < 0 ? -value : value;
    if (magnitude > peak) {
      peak = magnitude;
    }
    sumSquares += static_cast<double>(value) * value;
    ++count;
  }

  float dbfs() const {
    const double rms = count ? sqrt(sumSquares / count) : 0;
    return rms < 1 ? -140.0f : 20.0f * log10f(static_cast<float>(rms / 8388608.0));
  }

  const char* verdict() const {
    if (count == 0) return "NO DATA";
    if (allSame && first == 0) return "ALL ZERO (mic silent)";
    if (allSame) return "STUCK (same value every sample)";
    if (onlyTiny) return "FLOATING (nothing drives SD)";
    return "AUDIO";
  }

  bool hasAudio() const { return count && !allSame && !onlyTiny; }
};

bool startMic() {
  i2s.end();
  const int sck = pinsSwapped ? PIN_WS : PIN_SCK;
  const int ws = pinsSwapped ? PIN_SCK : PIN_WS;
  i2s.setPins(sck, ws, -1, PIN_SD);
  if (!i2s.begin(I2S_MODE_STD, SAMPLE_RATE, I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_STEREO,
                 I2S_STD_SLOT_BOTH)) {
    Serial.println("I2S start FAILED.");
    return false;
  }
  Serial.printf("\nI2S running: SCK=GPIO%d WS=GPIO%d SD=GPIO%d, %lu Hz, both channels.\n", sck,
                ws, PIN_SD, static_cast<unsigned long>(SAMPLE_RATE));
  // The INMP441 needs ~85 ms after the clock starts; skip its start-up noise.
  const unsigned long until = millis() + 300;
  while (millis() < until) {
    i2s.readBytes(reinterpret_cast<char*>(buffer), sizeof(buffer));
  }
  return true;
}

void printBar(float db) {
  // -90 dBFS (quiet room) .. -20 dBFS (shouting close to the mic)
  int filled = static_cast<int>((db + 90.0f) / 70.0f * 20.0f);
  filled = filled < 0 ? 0 : (filled > 20 ? 20 : filled);
  Serial.print('[');
  for (int i = 0; i < 20; ++i) Serial.print(i < filled ? '#' : ' ');
  Serial.print(']');
}

void printRaw() {
  const size_t bytes = i2s.readBytes(reinterpret_cast<char*>(buffer), sizeof(buffer));
  Serial.println("Raw 32-bit samples (left / right):");
  for (size_t i = 0; i + 1 < bytes / 4 && i < 16; i += 2) {
    Serial.printf("  %08lx  /  %08lx\n", static_cast<unsigned long>(buffer[i]),
                  static_cast<unsigned long>(buffer[i + 1]));
  }
}

void setup() {
  Serial.begin(115200);
  delay(1500);
  Serial.println("\n=== INMP441 microphone test ===");
  Serial.println("Expected wiring: VDD->3V3, GND->GND, SD->GPIO6, SCK->GPIO4, WS->GPIO5, L/R->GND");
  Serial.println("Keys: p = swap SCK/WS pins, r = raw samples");
  startMic();
}

void loop() {
  while (Serial.available() > 0) {
    const char key = static_cast<char>(Serial.read());
    if (key == 'p') {
      pinsSwapped = !pinsSwapped;
      startMic();
    } else if (key == 'r') {
      printRaw();
    }
  }

  Channel left, right;
  const unsigned long started = millis();
  while (millis() - started < REPORT_MS) {
    const size_t bytes = i2s.readBytes(reinterpret_cast<char*>(buffer), sizeof(buffer));
    for (size_t i = 0; i + 1 < bytes / 4; i += 2) {
      left.add(buffer[i]);
      right.add(buffer[i + 1]);
    }
  }

  Serial.printf("LEFT %6.1f dBFS ", left.dbfs());
  printBar(left.dbfs());
  Serial.printf(" %-30s | RIGHT %6.1f dBFS %s\n", left.verdict(), right.dbfs(), right.verdict());

  static unsigned long lastHint = 0;
  if (millis() - lastHint >= 5000) {
    lastHint = millis();
    if (left.hasAudio()) {
      Serial.println(">> Mic is sending on LEFT. Talk: the LEFT bar should jump. If it does, the mic works.");
    } else if (right.hasAudio()) {
      Serial.println(">> Mic is sending on RIGHT: its L/R pin is not at GND (connect L/R to GND).");
    } else {
      Serial.println(">> No audio on either channel. Check: VDD on 3V3 (not 5V), GND, the SD wire on GPIO6,");
      Serial.println("   solder joints on the mic pins. Then press p to try swapped SCK/WS.");
    }
  }
}
