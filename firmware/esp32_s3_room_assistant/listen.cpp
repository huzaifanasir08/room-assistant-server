#include "listen.h"

#include <math.h>

#include "mic.h"
#include "speech.h"

namespace {

constexpr size_t BLOCK_SAMPLES = 512;  // 32 ms at 16 kHz
constexpr uint32_t BLOCK_MS = BLOCK_SAMPLES * 1000 / MIC_SAMPLE_RATE_HZ;
constexpr uint32_t CALIBRATION_MS = 1000;
constexpr float THRESHOLD_ABOVE_FLOOR = 3.16f;  // +10 dB
constexpr float MIN_THRESHOLD_RMS = 300.0f;     // about -41 dBFS
constexpr size_t START_BLOCKS = 3;              // ~100 ms of loud audio starts a capture
constexpr size_t PREROLL_BLOCKS = 10;           // keep ~320 ms before the trigger
constexpr size_t END_SILENCE_BLOCKS = 25;       // ~800 ms pause ends the utterance
constexpr size_t MIN_VOICED_BLOCKS = 8;         // ignore sounds shorter than ~250 ms
constexpr uint32_t TAP_TIMEOUT_MS = 500;        // the speech tasks deliver every ~32 ms
constexpr uint32_t MAX_UTTERANCE_SECONDS = 10;
constexpr size_t MAX_UTTERANCE_SAMPLES = MIC_SAMPLE_RATE_HZ * MAX_UTTERANCE_SECONDS;

enum class State { Idle, Waiting, Capturing };

State state = State::Idle;
float thresholdRms = MIN_THRESHOLD_RMS;
int16_t block[BLOCK_SAMPLES];
int16_t preroll[PREROLL_BLOCKS][BLOCK_SAMPLES];
size_t prerollNext = 0;
size_t prerollFilled = 0;
size_t loudBlocks = 0;
int16_t* utterance = nullptr;
size_t utteranceSamples = 0;
size_t voicedBlocks = 0;
size_t silentBlocks = 0;

float toDbfs(float rms) {
  return rms > 0.0f ? 20.0f * log10f(rms / 32768.0f) : -120.0f;
}

// With on-board speech running, the audio comes from its copy of the
// microphone stream; otherwise straight from the microphone.
bool readBlock() {
  size_t filled = 0;
  while (filled < BLOCK_SAMPLES) {
    const size_t read = speechReady()
                            ? speechReadAudio(block + filled, BLOCK_SAMPLES - filled, TAP_TIMEOUT_MS)
                            : micRead(block + filled, BLOCK_SAMPLES - filled);
    if (read == 0) {
      return false;
    }
    filled += read;
  }
  return true;
}

float blockRms() {
  double sumSquares = 0.0;
  for (size_t i = 0; i < BLOCK_SAMPLES; ++i) {
    sumSquares += static_cast<double>(block[i]) * block[i];
  }
  return sqrt(sumSquares / BLOCK_SAMPLES);
}

void resetWaiting() {
  state = State::Waiting;
  prerollNext = 0;
  prerollFilled = 0;
  loudBlocks = 0;
}

void pushPreroll() {
  memcpy(preroll[prerollNext], block, sizeof(block));
  prerollNext = (prerollNext + 1) % PREROLL_BLOCKS;
  prerollFilled = min(prerollFilled + 1, PREROLL_BLOCKS);
}

void appendBlock(const int16_t* samples) {
  const size_t room = MAX_UTTERANCE_SAMPLES - utteranceSamples;
  const size_t count = min(room, BLOCK_SAMPLES);
  memcpy(utterance + utteranceSamples, samples, count * sizeof(int16_t));
  utteranceSamples += count;
}

void startCapture() {
  utteranceSamples = 0;
  // Copy the pre-roll oldest-first so the start of the first word is kept.
  const size_t oldest = (prerollNext + PREROLL_BLOCKS - prerollFilled) % PREROLL_BLOCKS;
  for (size_t i = 0; i < prerollFilled; ++i) {
    appendBlock(preroll[(oldest + i) % PREROLL_BLOCKS]);
  }
  voicedBlocks = loudBlocks;
  silentBlocks = 0;
  state = State::Capturing;
  Serial.println("Heard speech, recording...");
}

}  // namespace

bool listenStart() {
  if (!micReady()) {
    Serial.println("Microphone is not initialized.");
    return false;
  }
  if (utterance == nullptr) {
    utterance = static_cast<int16_t*>(ps_malloc(MAX_UTTERANCE_SAMPLES * sizeof(int16_t)));
    if (utterance == nullptr) {
      Serial.println("Could not allocate the listening buffer (is PSRAM enabled?).");
      return false;
    }
  }

  Serial.println("Measuring room noise for 1 s, stay quiet...");
  double sumRms = 0.0;
  size_t blocks = 0;
  for (uint32_t elapsed = 0; elapsed < CALIBRATION_MS; elapsed += BLOCK_MS) {
    if (!readBlock()) {
      Serial.println("Microphone read failed during calibration.");
      return false;
    }
    sumRms += blockRms();
    ++blocks;
  }
  const float floorRms = blocks ? sumRms / blocks : 0.0f;
  thresholdRms = max(floorRms * THRESHOLD_ABOVE_FLOOR, MIN_THRESHOLD_RMS);

  Serial.printf("Listening. Noise floor %.1f dBFS, speech threshold %.1f dBFS. Speak any time; 't' stops.\n",
                toDbfs(floorRms), toDbfs(thresholdRms));
  if (floorRms < 1.0f) {
    Serial.println(
        "WARNING: the microphone is sending pure digital silence, so no speech can be "
        "detected. A working INMP441 always has some noise. Check VDD = 3.3 V at the "
        "mic, the solder joints, and the L/R slot ('l' switches it), or replace the mic.");
  }
  resetWaiting();
  return true;
}

void listenStop() {
  state = State::Idle;
  free(utterance);
  utterance = nullptr;
  Serial.println("Listening stopped.");
}

void listenFlush() {
  speechFlushAudio();
  if (state != State::Idle) {
    resetWaiting();
  }
}

bool listenActive() {
  return state != State::Idle;
}

bool listenCapturing() {
  return state == State::Capturing;
}

bool listenPoll(const int16_t** pcm, size_t* sampleCount) {
  if (state == State::Idle) {
    return false;
  }
  if (!readBlock()) {
    if (speechReady()) {
      // The recognizer's audio paused (it is paused during an upload, or was
      // briefly held up); not a broken microphone. Start the block again.
      Serial.println("No audio from the recognizer for 0.5 s; still listening.");
      return false;
    }
    Serial.println("Microphone read failed; stopping listening.");
    listenStop();
    return false;
  }

  const bool loud = blockRms() >= thresholdRms;

  if (state == State::Waiting) {
    pushPreroll();
    loudBlocks = loud ? loudBlocks + 1 : 0;
    if (loudBlocks >= START_BLOCKS) {
      startCapture();
    }
    return false;
  }

  appendBlock(block);
  if (loud) {
    ++voicedBlocks;
    silentBlocks = 0;
  } else {
    ++silentBlocks;
  }

  const bool paused = silentBlocks >= END_SILENCE_BLOCKS;
  const bool full = utteranceSamples >= MAX_UTTERANCE_SAMPLES;
  if (!paused && !full) {
    return false;
  }

  if (voicedBlocks < MIN_VOICED_BLOCKS) {
    Serial.println("Too short, ignored. Listening...");
    resetWaiting();
    return false;
  }

  *pcm = utterance;
  *sampleCount = utteranceSamples;
  resetWaiting();
  return true;
}
