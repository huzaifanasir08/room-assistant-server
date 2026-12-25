#include "adpcm.h"

namespace {

const int8_t INDEX_TABLE[16] = {-1, -1, -1, -1, 2, 4, 6, 8, -1, -1, -1, -1, 2, 4, 6, 8};
const int16_t STEP_TABLE[89] = {
    7,     8,     9,     10,    11,    12,    13,    14,    16,    17,    19,    21,    23,
    25,    28,    31,    34,    37,    41,    45,    50,    55,    60,    66,    73,    80,
    88,    97,    107,   118,   130,   143,   157,   173,   190,   209,   230,   253,   279,
    307,   337,   371,   408,   449,   494,   544,   598,   658,   724,   796,   876,   963,
    1060,  1166,  1282,  1411,  1552,  1707,  1878,  2066,  2272,  2499,  2749,  3024,  3327,
    3660,  4026,  4428,  4871,  5358,  5894,  6484,  7132,  7845,  8630,  9493,  10442, 11487,
    12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767};

struct State {
  int32_t predictor;
  int32_t index;
};

// Applies one 4-bit code to the state and returns the new sample.
inline int16_t step(State& state, uint8_t code) {
  const int32_t stepSize = STEP_TABLE[state.index];
  int32_t diff = stepSize >> 3;
  if (code & 4) diff += stepSize;
  if (code & 2) diff += stepSize >> 1;
  if (code & 1) diff += stepSize >> 2;
  state.predictor += (code & 8) ? -diff : diff;
  state.predictor = constrain(state.predictor, -32768, 32767);
  state.index = constrain(state.index + INDEX_TABLE[code], 0, 88);
  return static_cast<int16_t>(state.predictor);
}

inline uint8_t encodeSample(State& state, int16_t sample) {
  const int32_t stepSize = STEP_TABLE[state.index];
  int32_t delta = sample - state.predictor;
  uint8_t code = 0;
  if (delta < 0) {
    code = 8;
    delta = -delta;
  }
  if (delta >= stepSize) {
    code |= 4;
    delta -= stepSize;
  }
  if (delta >= stepSize >> 1) {
    code |= 2;
    delta -= stepSize >> 1;
  }
  if (delta >= stepSize >> 2) {
    code |= 1;
  }
  step(state, code);  // track the decoder exactly
  return code;
}

}  // namespace

size_t adpcmEncodedSize(size_t samples) {
  const size_t fullBlocks = samples / ADPCM_SAMPLES_PER_BLOCK;
  const size_t rest = samples % ADPCM_SAMPLES_PER_BLOCK;
  return fullBlocks * ADPCM_BLOCK_BYTES + (rest > 0 ? 4 + rest / 2 : 0);
}

size_t adpcmEncode(const int16_t* pcm, size_t count, uint8_t* out) {
  State state{0, 0};
  uint8_t* cursor = out;
  for (size_t start = 0; start < count; start += ADPCM_SAMPLES_PER_BLOCK) {
    const size_t blockSamples = min(ADPCM_SAMPLES_PER_BLOCK, count - start);
    const int16_t* block = pcm + start;
    state.predictor = block[0];
    *cursor++ = static_cast<uint8_t>(block[0] & 0xFF);
    *cursor++ = static_cast<uint8_t>((block[0] >> 8) & 0xFF);
    *cursor++ = static_cast<uint8_t>(state.index);
    *cursor++ = 0;
    for (size_t i = 1; i < blockSamples; i += 2) {
      const uint8_t low = encodeSample(state, block[i]);
      const uint8_t high = i + 1 < blockSamples ? encodeSample(state, block[i + 1]) : 0;
      *cursor++ = low | (high << 4);
    }
  }
  return cursor - out;
}

size_t adpcmDecodeBlock(const uint8_t* block, size_t bytes, int16_t* out) {
  if (bytes < 4 || bytes > ADPCM_BLOCK_BYTES || block[2] > 88 || block[3] != 0) {
    return 0;
  }
  State state{static_cast<int16_t>(block[0] | (block[1] << 8)), block[2]};
  size_t written = 0;
  out[written++] = static_cast<int16_t>(state.predictor);
  for (size_t i = 4; i < bytes; ++i) {
    out[written++] = step(state, block[i] & 0x0F);
    out[written++] = step(state, block[i] >> 4);
  }
  return written;
}
