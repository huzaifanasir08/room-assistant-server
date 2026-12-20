#include "mic.h"

#include <ESP_I2S.h>
#include <math.h>

namespace {

constexpr int DEFAULT_MIC_SHIFT = 14;  // about +12 dB over a plain >> 16
constexpr int MIN_MIC_SHIFT = 8;
constexpr int MAX_MIC_SHIFT = 18;
constexpr uint32_t STARTUP_DISCARD_MS = 200;  // INMP441 settling time
constexpr uint32_t RECORD_DISCARD_MS = 50;    // stale DMA buffers
constexpr size_t READ_FRAMES = 256;
constexpr float DC_BLOCK_POLE = 0.995f;

I2SClass i2s;
bool ready = false;
int8_t sckPin = MIC_PIN_SCK;
int8_t wsPin = MIC_PIN_WS;
bool rightSlot = MIC_DEFAULT_RIGHT_SLOT;
int shift = DEFAULT_MIC_SHIFT;
int32_t rawFrames[READ_FRAMES];
float dcPreviousInput = 0.0f;
float dcPreviousOutput = 0.0f;

int16_t convertFrame(int32_t frame) {
  // The INMP441 sends 24-bit samples left-aligned in a 32-bit slot.
  const float input = static_cast<float>(frame >> shift);
  const float output = input - dcPreviousInput + DC_BLOCK_POLE * dcPreviousOutput;
  dcPreviousInput = input;
  dcPreviousOutput = output;

  if (output > 32767.0f) {
    return 32767;
  }
  if (output < -32768.0f) {
    return -32768;
  }
  return static_cast<int16_t>(lrintf(output));
}

struct StatsAccumulator {
  size_t count = 0;
  double sumSquares = 0.0;
  uint16_t peak = 0;

  void add(const int16_t* samples, size_t n) {
    for (size_t i = 0; i < n; ++i) {
      const int32_t sample = samples[i];
      sumSquares += static_cast<double>(sample) * sample;
      peak = max(peak, static_cast<uint16_t>(abs(sample)));
    }
    count += n;
  }

  AudioStats finish() const {
    AudioStats stats{};
    stats.samples = count;
    stats.durationMs = count * 1000 / MIC_SAMPLE_RATE_HZ;
    stats.bytes = count * sizeof(int16_t);
    stats.rms = count ? sqrt(sumSquares / count) : 0.0f;
    stats.peak = peak;
    stats.rmsDbfs = stats.rms > 0.0f ? 20.0f * log10f(stats.rms / 32768.0f) : -120.0f;
    return stats;
  }
};

void discard(uint32_t durationMs) {
  int16_t scratch[READ_FRAMES];
  size_t remaining = MIC_SAMPLE_RATE_HZ * durationMs / 1000;
  while (remaining > 0) {
    const size_t read = micRead(scratch, min(remaining, READ_FRAMES));
    if (read == 0) {
      return;
    }
    remaining -= read;
  }
}

}  // namespace

bool micBegin() {
  if (ready) {
    i2s.end();
    ready = false;
  }

  i2s.setPins(sckPin, wsPin, -1, MIC_PIN_SD);
  const int8_t slot = rightSlot ? I2S_STD_SLOT_RIGHT : I2S_STD_SLOT_LEFT;
  if (!i2s.begin(I2S_MODE_STD, MIC_SAMPLE_RATE_HZ, I2S_DATA_BIT_WIDTH_32BIT,
                 I2S_SLOT_MODE_MONO, slot)) {
    Serial.printf("Microphone I2S init failed (error %d).\n", i2s.lastError());
    return false;
  }

  ready = true;
  dcPreviousInput = 0.0f;
  dcPreviousOutput = 0.0f;
  discard(STARTUP_DISCARD_MS);
  Serial.printf("Microphone ready: INMP441 SCK=%d WS=%d SD=%d, %s slot, %lu Hz, shift=%d\n",
                sckPin, wsPin, MIC_PIN_SD, rightSlot ? "right" : "left",
                static_cast<unsigned long>(MIC_SAMPLE_RATE_HZ), shift);
  return true;
}

bool micSwapClockPins() {
  const int8_t previousSck = sckPin;
  sckPin = wsPin;
  wsPin = previousSck;
  return micBegin();
}

bool micToggleSlot() {
  rightSlot = !rightSlot;
  return micBegin();
}

bool micReady() {
  return ready;
}

int micShift() {
  return shift;
}

void micSetShift(int newShift) {
  shift = constrain(newShift, MIN_MIC_SHIFT, MAX_MIC_SHIFT);
}

size_t micRead(int16_t* out, size_t maxSamples) {
  if (!ready || maxSamples == 0) {
    return 0;
  }

  const size_t frames = min(maxSamples, READ_FRAMES);
  const size_t bytesRead = i2s.readBytes(reinterpret_cast<char*>(rawFrames),
                                         frames * sizeof(int32_t));
  const size_t framesRead = bytesRead / sizeof(int32_t);
  for (size_t i = 0; i < framesRead; ++i) {
    out[i] = convertFrame(rawFrames[i]);
  }
  return framesRead;
}

void micPrintRawFrames(size_t count) {
  if (!ready) {
    Serial.println("Microphone is not initialized.");
    return;
  }
  count = min(count, READ_FRAMES);
  const size_t bytesRead = i2s.readBytes(reinterpret_cast<char*>(rawFrames),
                                         count * sizeof(int32_t));
  const size_t framesRead = bytesRead / sizeof(int32_t);
  size_t nonZeroLowBytes = 0;
  for (size_t i = 0; i < framesRead; ++i) {
    if ((rawFrames[i] & 0xFF) != 0) {
      ++nonZeroLowBytes;
    }
  }

  Serial.printf("Raw I2S frames (%u read; the INMP441 low byte should be 00):\n",
                static_cast<unsigned>(framesRead));
  for (size_t i = 0; i < min(framesRead, static_cast<size_t>(16)); ++i) {
    Serial.printf("  %08lX%s", static_cast<unsigned long>(rawFrames[i]),
                  (i % 4 == 3) ? "\n" : "");
  }
  Serial.printf("Frames with a non-zero low byte: %u of %u%s\n",
                static_cast<unsigned>(nonZeroLowBytes),
                static_cast<unsigned>(framesRead),
                nonZeroLowBytes ? "  <-- timing/wiring problem" : "  (OK)");
}

int16_t* micRecord(uint32_t seconds, size_t* sampleCount) {
  *sampleCount = 0;
  if (!ready) {
    Serial.println("Microphone is not initialized.");
    return nullptr;
  }
  if (seconds == 0 || seconds > MIC_MAX_RECORD_SECONDS) {
    Serial.printf("Recording length must be 1-%lu seconds.\n",
                  static_cast<unsigned long>(MIC_MAX_RECORD_SECONDS));
    return nullptr;
  }
  if (!psramFound()) {
    Serial.println("PSRAM not found: set Tools > PSRAM to \"OPI PSRAM\".");
    return nullptr;
  }

  const size_t total = MIC_SAMPLE_RATE_HZ * seconds;
  int16_t* buffer = static_cast<int16_t*>(ps_malloc(total * sizeof(int16_t)));
  if (buffer == nullptr) {
    Serial.println("Could not allocate the recording buffer in PSRAM.");
    return nullptr;
  }

  discard(RECORD_DISCARD_MS);
  size_t filled = 0;
  while (filled < total) {
    const size_t read = micRead(buffer + filled, total - filled);
    if (read == 0) {
      Serial.println("Microphone read failed during recording.");
      free(buffer);
      return nullptr;
    }
    filled += read;
  }

  *sampleCount = filled;
  return buffer;
}

AudioStats micMeasure(uint32_t durationMs) {
  int16_t chunk[READ_FRAMES];
  size_t remaining = MIC_SAMPLE_RATE_HZ * durationMs / 1000;
  StatsAccumulator accumulator;
  while (remaining > 0) {
    const size_t read = micRead(chunk, min(remaining, READ_FRAMES));
    if (read == 0) {
      break;
    }
    accumulator.add(chunk, read);
    remaining -= read;
  }
  return accumulator.finish();
}

AudioStats computeAudioStats(const int16_t* samples, size_t count) {
  StatsAccumulator accumulator;
  accumulator.add(samples, count);
  return accumulator.finish();
}

void printAudioStats(const char* label, const AudioStats& stats) {
  Serial.printf("%s samples=%u duration_ms=%lu bytes=%u rms=%.1f (%.1f dBFS) peak=%u%s\n",
                label, static_cast<unsigned>(stats.samples),
                static_cast<unsigned long>(stats.durationMs),
                static_cast<unsigned>(stats.bytes), stats.rms, stats.rmsDbfs,
                stats.peak, stats.peak >= 32767 ? " CLIPPING" : "");
}
