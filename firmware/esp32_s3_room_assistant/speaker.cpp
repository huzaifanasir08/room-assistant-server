#include "speaker.h"

#include <ESP_I2S.h>
#include <Preferences.h>
#include <math.h>

namespace {

// Software volume (speakerSetVolume). The default, 50 %, keeps the 4 ohm
// speaker from drawing enough current to sag the USB 5 V supply and reset the
// board.
constexpr const char* PREFS_NAMESPACE = "speaker";
constexpr const char* PREFS_VOLUME_KEY = "volume";
uint8_t volumePercent = SPEAKER_DEFAULT_VOLUME;
float gain = SPEAKER_DEFAULT_VOLUME / 100.0f;
constexpr size_t CHUNK_FRAMES = 256;
constexpr uint32_t AMP_WAKE_MS = 10;
constexpr uint32_t TAIL_SILENCE_MS = 60;  // flushes the DMA before shutdown
constexpr uint32_t BEEP_RATE_HZ = 16000;

I2SClass amp;
int16_t stereo[CHUNK_FRAMES * 2];

bool start(uint32_t sampleRateHz) {
  amp.setPins(AMP_PIN_BCLK, AMP_PIN_LRC, AMP_PIN_DIN);
  // Stereo with the same sample in both slots plays whichever channel the
  // amplifier's SD/channel setting selects.
  if (!amp.begin(I2S_MODE_STD, sampleRateHz, I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO)) {
    Serial.printf("Speaker I2S init failed (error %d).\n", amp.lastError());
    return false;
  }
  digitalWrite(AMP_PIN_SD, HIGH);
  delay(AMP_WAKE_MS);
  return true;
}

bool writeFrames(size_t frames) {
  const size_t bytes = frames * 2 * sizeof(int16_t);
  return amp.write(reinterpret_cast<const uint8_t*>(stereo), bytes) == bytes;
}

void stop(uint32_t sampleRateHz) {
  memset(stereo, 0, sizeof(stereo));
  size_t remaining = sampleRateHz * TAIL_SILENCE_MS / 1000;
  while (remaining > 0) {
    const size_t frames = min(remaining, CHUNK_FRAMES);
    writeFrames(frames);
    remaining -= frames;
  }
  digitalWrite(AMP_PIN_SD, LOW);
  amp.end();
}

int16_t scaled(float sample) {
  return static_cast<int16_t>(constrain(sample * gain, -32768.0f, 32767.0f));
}

}  // namespace

void speakerBegin() {
  pinMode(AMP_PIN_SD, OUTPUT);
  digitalWrite(AMP_PIN_SD, LOW);
  Preferences prefs;
  if (prefs.begin(PREFS_NAMESPACE, true)) {
    volumePercent = min<uint8_t>(prefs.getUChar(PREFS_VOLUME_KEY, SPEAKER_DEFAULT_VOLUME), 100);
    prefs.end();
  }
  gain = volumePercent / 100.0f;
}

void speakerSetVolume(uint8_t percent) {
  percent = min<uint8_t>(percent, 100);
  if (percent == volumePercent) {
    return;
  }
  volumePercent = percent;
  gain = percent / 100.0f;
  Preferences prefs;
  if (prefs.begin(PREFS_NAMESPACE, false)) {
    prefs.putUChar(PREFS_VOLUME_KEY, percent);
    prefs.end();
  }
}

uint8_t speakerVolume() {
  return volumePercent;
}

PlayResult speakerPlay(const int16_t* samples, size_t count, uint32_t sampleRateHz,
                       StopCheck shouldStop) {
  if (!start(sampleRateHz)) {
    return PlayResult::Failed;
  }

  bool ok = true;
  bool stopped = false;
  for (size_t offset = 0; offset < count && ok; offset += CHUNK_FRAMES) {
    if (shouldStop != nullptr && shouldStop()) {
      stopped = true;
      break;
    }
    const size_t frames = min(CHUNK_FRAMES, count - offset);
    for (size_t i = 0; i < frames; ++i) {
      const int16_t sample = scaled(samples[offset + i]);
      stereo[2 * i] = sample;
      stereo[2 * i + 1] = sample;
    }
    ok = writeFrames(frames);
  }

  stop(sampleRateHz);
  if (!ok) {
    Serial.println("Speaker write failed.");
    return PlayResult::Failed;
  }
  return stopped ? PlayResult::Stopped : PlayResult::Done;
}

namespace {
uint32_t streamRateHz = 0;
}

bool speakerStreamBegin(uint32_t sampleRateHz) {
  if (streamRateHz != 0 || !start(sampleRateHz)) {
    return false;
  }
  streamRateHz = sampleRateHz;
  return true;
}

bool speakerStreamWrite(const int16_t* samples, size_t count) {
  if (streamRateHz == 0) {
    return false;
  }
  for (size_t offset = 0; offset < count; offset += CHUNK_FRAMES) {
    const size_t frames = min(CHUNK_FRAMES, count - offset);
    for (size_t i = 0; i < frames; ++i) {
      const int16_t sample = samples == nullptr ? 0 : scaled(samples[offset + i]);
      stereo[2 * i] = sample;
      stereo[2 * i + 1] = sample;
    }
    if (!writeFrames(frames)) {
      Serial.println("Speaker write failed.");
      return false;
    }
  }
  return true;
}

void speakerStreamEnd() {
  if (streamRateHz != 0) {
    stop(streamRateHz);
    streamRateHz = 0;
  }
}

bool speakerBeep(uint32_t frequencyHz, uint32_t durationMs) {
  if (!start(BEEP_RATE_HZ)) {
    return false;
  }

  const size_t total = BEEP_RATE_HZ * durationMs / 1000;
  const float step = 2.0f * PI * frequencyHz / BEEP_RATE_HZ;
  bool ok = true;
  for (size_t offset = 0; offset < total && ok; offset += CHUNK_FRAMES) {
    const size_t frames = min(CHUNK_FRAMES, total - offset);
    for (size_t i = 0; i < frames; ++i) {
      const int16_t sample = scaled(16000.0f * sinf(step * (offset + i)));
      stereo[2 * i] = sample;
      stereo[2 * i + 1] = sample;
    }
    ok = writeFrames(frames);
  }

  stop(BEEP_RATE_HZ);
  return ok;
}
