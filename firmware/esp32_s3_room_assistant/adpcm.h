#pragma once

#include <Arduino.h>

// IMA ADPCM in the WAV block layout, mono, matching the server's
// app/core/adpcm.py: a quarter of the size of 16-bit PCM. Each 256-byte block
// holds 505 samples: the first sample (int16), the step index (uint8), a zero
// byte, then 252 bytes of 4-bit codes, low nibble first.

constexpr size_t ADPCM_BLOCK_BYTES = 256;
constexpr size_t ADPCM_SAMPLES_PER_BLOCK = (ADPCM_BLOCK_BYTES - 4) * 2 + 1;  // 505

// Bytes needed to encode `samples` samples.
size_t adpcmEncodedSize(size_t samples);

// Encodes `count` samples into `out` (adpcmEncodedSize(count) bytes); the last
// block holds what is left. Returns the bytes written.
size_t adpcmEncode(const int16_t* pcm, size_t count, uint8_t* out);

// Decodes one block of `bytes` (4 to ADPCM_BLOCK_BYTES) into `out`, which must
// hold ADPCM_SAMPLES_PER_BLOCK samples. Returns the samples written, or 0 if
// the block header is invalid.
size_t adpcmDecodeBlock(const uint8_t* block, size_t bytes, int16_t* out);
