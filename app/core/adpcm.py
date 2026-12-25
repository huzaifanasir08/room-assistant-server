"""IMA ADPCM in the WAV block layout (mono), and 16 kHz resampling.

The ESP32 firmware sends questions and plays replies in this format: a quarter
of the size of 16-bit PCM, which matters on its slow link to the VPS. Each
block starts with the first sample and the step index, so a decoder never
drifts across blocks:

    int16 first sample | uint8 step index | uint8 0 | (BLOCK_BYTES - 4) bytes,
    two 4-bit codes per byte, low nibble first.
"""

import struct

import numpy as np

BLOCK_BYTES = 256
SAMPLES_PER_BLOCK = (BLOCK_BYTES - 4) * 2 + 1  # 505
SAMPLE_RATE_HZ = 16000
WAV_FORMAT_IMA_ADPCM = 0x11

INDEX_TABLE = (-1, -1, -1, -1, 2, 4, 6, 8, -1, -1, -1, -1, 2, 4, 6, 8)
STEP_TABLE = (
    7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41,
    45, 50, 55, 60, 66, 73, 80, 88, 97, 107, 118, 130, 143, 157, 173, 190, 209,
    230, 253, 279, 307, 337, 371, 408, 449, 494, 544, 598, 658, 724, 796, 876,
    963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066, 2272, 2499, 2749, 3024,
    3327, 3660, 4026, 4428, 4871, 5358, 5894, 6484, 7132, 7845, 8630, 9493,
    10442, 11487, 12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086,
    29794, 32767,
)


class AdpcmError(ValueError):
    pass


def _to_samples(pcm: bytes) -> list[int]:
    samples = np.frombuffer(pcm, dtype="<i2")
    return samples.tolist()


def _from_samples(samples: list[int]) -> bytes:
    return np.asarray(samples, dtype="<i2").tobytes()


def decode_blocks(data: bytes) -> bytes:
    """Decodes ADPCM blocks to 16-bit little-endian PCM. The last block may be short."""
    out: list[int] = []
    steps = STEP_TABLE
    indexes = INDEX_TABLE
    for start in range(0, len(data), BLOCK_BYTES):
        block = data[start : start + BLOCK_BYTES]
        if len(block) < 4:
            raise AdpcmError("ADPCM block shorter than its header")
        predictor, index, reserved = struct.unpack_from("<hBB", block)
        if index > 88 or reserved != 0:
            raise AdpcmError("ADPCM block header is invalid")
        out.append(predictor)
        for byte in block[4:]:
            for code in (byte & 0x0F, byte >> 4):
                step = steps[index]
                diff = step >> 3
                if code & 4:
                    diff += step
                if code & 2:
                    diff += step >> 1
                if code & 1:
                    diff += step >> 2
                if code & 8:
                    predictor -= diff
                    if predictor < -32768:
                        predictor = -32768
                else:
                    predictor += diff
                    if predictor > 32767:
                        predictor = 32767
                index += indexes[code]
                if index < 0:
                    index = 0
                elif index > 88:
                    index = 88
                out.append(predictor)
    return _from_samples(out)


def encode_blocks(pcm: bytes) -> bytes:
    """Encodes 16-bit little-endian PCM; the last block holds what is left."""
    if len(pcm) % 2:
        raise AdpcmError("PCM must contain complete 16-bit samples")
    samples = _to_samples(pcm)
    steps = STEP_TABLE
    indexes = INDEX_TABLE
    out = bytearray()
    index = 0
    for start in range(0, len(samples), SAMPLES_PER_BLOCK):
        chunk = samples[start : start + SAMPLES_PER_BLOCK]
        predictor = chunk[0]
        out += struct.pack("<hBB", predictor, index, 0)
        codes: list[int] = []
        for sample in chunk[1:]:
            step = steps[index]
            delta = sample - predictor
            code = 0
            if delta < 0:
                code = 8
                delta = -delta
            diff = step >> 3
            if delta >= step:
                code |= 4
                delta -= step
                diff += step
            if delta >= step >> 1:
                code |= 2
                delta -= step >> 1
                diff += step >> 1
            if delta >= step >> 2:
                code |= 1
                diff += step >> 2
            if code & 8:
                predictor -= diff
                if predictor < -32768:
                    predictor = -32768
            else:
                predictor += diff
                if predictor > 32767:
                    predictor = 32767
            index += indexes[code]
            if index < 0:
                index = 0
            elif index > 88:
                index = 88
            codes.append(code)
        if len(codes) % 2:
            codes.append(0)
        out += bytes(codes[i] | (codes[i + 1] << 4) for i in range(0, len(codes), 2))
    return bytes(out)


def decoded_size(encoded_bytes: int) -> int:
    """Bytes of PCM that encoded_bytes of ADPCM decode to (at most)."""
    full, rest = divmod(encoded_bytes, BLOCK_BYTES)
    samples = full * SAMPLES_PER_BLOCK
    if rest >= 4:
        samples += 1 + (rest - 4) * 2
    return samples * 2


def resample(pcm: bytes, source_rate_hz: int, target_rate_hz: int) -> bytes:
    """Resamples 16-bit mono PCM: windowed-sinc low-pass, then linear interpolation."""
    if source_rate_hz == target_rate_hz:
        return pcm
    samples = np.frombuffer(pcm, dtype="<i2").astype(np.float32)
    if samples.size == 0:
        return b""
    if target_rate_hz < source_rate_hz:
        cutoff = 0.45 * target_rate_hz / source_rate_hz  # cycles per source sample
        taps = np.arange(-31, 32, dtype=np.float32)
        kernel = 2 * cutoff * np.sinc(2 * cutoff * taps) * np.hamming(taps.size)
        kernel /= kernel.sum()
        samples = np.convolve(samples, kernel, mode="same")
    count = int(samples.size * target_rate_hz / source_rate_hz)
    positions = np.arange(count, dtype=np.float64) * (source_rate_hz / target_rate_hz)
    resampled = np.interp(positions, np.arange(samples.size), samples)
    return np.clip(np.round(resampled), -32768, 32767).astype("<i2").tobytes()


def ima_adpcm_wav(blocks: bytes, sample_count: int, sample_rate_hz: int) -> bytes:
    """Wraps ADPCM blocks in a standard WAV file (format 0x11)."""
    average_bytes = sample_rate_hz * BLOCK_BYTES // SAMPLES_PER_BLOCK
    fmt = struct.pack(
        "<HHIIHHHH",
        WAV_FORMAT_IMA_ADPCM,
        1,
        sample_rate_hz,
        average_bytes,
        BLOCK_BYTES,
        4,
        2,
        SAMPLES_PER_BLOCK,
    )
    fact = struct.pack("<I", sample_count)
    chunks = (
        b"fmt " + struct.pack("<I", len(fmt)) + fmt
        + b"fact" + struct.pack("<I", len(fact)) + fact
        + b"data" + struct.pack("<I", len(blocks)) + blocks
    )
    if len(blocks) % 2:
        chunks += b"\x00"
    return b"RIFF" + struct.pack("<I", 4 + len(chunks)) + b"WAVE" + chunks

