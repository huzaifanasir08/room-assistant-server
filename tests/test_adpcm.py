import numpy as np
import pytest

from app.core import adpcm


def test_round_trip_keeps_speech_like_audio() -> None:
    t = np.arange(16000) / 16000
    rng = np.random.default_rng(1)
    signal = 8000 * np.sin(2 * np.pi * 440 * t) + rng.normal(0, 500, t.size)
    pcm = signal.astype("<i2")

    decoded = np.frombuffer(adpcm.decode_blocks(adpcm.encode_blocks(pcm.tobytes())), "<i2")

    original = pcm.astype(float)
    error = original - decoded[: pcm.size].astype(float)
    snr_db = 10 * np.log10((original**2).sum() / (error**2).sum())
    assert snr_db > 20


@pytest.mark.parametrize("samples", [1, 2, 504, 505, 506, 1011])
def test_partial_last_block_decodes_to_the_same_length(samples: int) -> None:
    pcm = np.arange(samples, dtype="<i2").tobytes()
    encoded = adpcm.encode_blocks(pcm)

    decoded = adpcm.decode_blocks(encoded)

    assert len(decoded) // 2 in (samples, samples + 1)  # a block pads to whole bytes
    assert adpcm.decoded_size(len(encoded)) == len(decoded)
    assert len(encoded) <= -(-samples // adpcm.SAMPLES_PER_BLOCK) * adpcm.BLOCK_BYTES


def test_resample_to_16_khz_keeps_the_duration() -> None:
    pcm = np.zeros(22050, dtype="<i2").tobytes()

    assert len(adpcm.resample(pcm, 22050, 16000)) // 2 == 16000


def test_odd_pcm_is_rejected() -> None:
    with pytest.raises(adpcm.AdpcmError):
        adpcm.encode_blocks(b"\x01")
