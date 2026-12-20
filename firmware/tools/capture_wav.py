"""Capture a recording from the ESP32 over USB serial and save it as a WAV.

Close the Arduino Serial Monitor first (only one program can hold the port).

    python capture_wav.py                 # auto-detect port, saves capture.wav
    python capture_wav.py --port COM5 --out test.wav

The script sends the firmware's `w` command, so start speaking when it says
"Speak now". It then prints level, clipping and envelope figures that show
whether the recording looks like speech or like noise.
Requires: pyserial (pip install pyserial); numpy is optional, for analysis.
"""

import argparse
import sys
import time
import wave
from pathlib import Path

import serial
from serial.tools import list_ports

ESPRESSIF_USB_VID = 0x303A
BEGIN_MARKER = b"PCM_BEGIN"
END_MARKER = b"PCM_END"


def find_port() -> str:
    ports = list(list_ports.comports())
    for port in ports:
        if port.vid == ESPRESSIF_USB_VID:
            return port.device
    if len(ports) == 1:
        return ports[0].device
    names = ", ".join(f"{p.device} ({p.description})" for p in ports) or "none"
    sys.exit(f"Could not pick a serial port automatically; use --port. Found: {names}")


def open_port(name: str) -> serial.Serial:
    port = serial.Serial()
    port.port = name
    port.baudrate = 115200
    port.timeout = 1
    # Keep DTR/RTS low so opening the port does not reset boards with a
    # USB-UART bridge.
    port.dtr = False
    port.rts = False
    port.open()
    return port


def read_recording(port: serial.Serial, timeout_s: float) -> tuple[bytes, int, int]:
    deadline = time.monotonic() + timeout_s
    while time.monotonic() < deadline:
        line = port.readline()
        if not line:
            continue
        text = line.decode("utf-8", errors="replace").rstrip()
        if not line.startswith(BEGIN_MARKER):
            print(f"  device: {text}")
            continue

        _, size, rate, shift = text.split()
        size, rate = int(size), int(rate)
        print(f"  receiving {size} bytes at {rate} Hz (mic shift {shift})...")
        data = port.read(size)
        if len(data) != size:
            sys.exit(f"Only received {len(data)} of {size} bytes.")
        trailer = port.read_until(END_MARKER, 64)
        if not trailer.endswith(END_MARKER):
            print("  warning: end marker missing; the recording may be misaligned.")
        return data, rate, int(shift)
    sys.exit("Timed out waiting for the recording. Is firmware 0.2.1+ running?")


def save_wav(path: Path, pcm: bytes, rate: int) -> None:
    with wave.open(str(path), "wb") as wav_file:
        wav_file.setnchannels(1)
        wav_file.setsampwidth(2)
        wav_file.setframerate(rate)
        wav_file.writeframes(pcm)


def analyze(pcm: bytes, rate: int) -> None:
    try:
        import numpy as np
    except ImportError:
        print("numpy not installed; skipping analysis.")
        return

    samples = np.frombuffer(pcm, dtype="<i2").astype(np.float64)
    full_scale = 32768.0
    rms = np.sqrt(np.mean(samples**2))
    clipped = np.mean(np.abs(samples) >= 32767) * 100
    print(f"\nduration {len(samples) / rate:.2f} s, RMS {20 * np.log10(max(rms, 1) / full_scale):.1f} dBFS, "
          f"peak {int(np.max(np.abs(samples)))}, clipped samples {clipped:.2f}%, "
          f"DC offset {np.mean(samples):.0f}")

    window = rate // 10
    frames = samples[: len(samples) // window * window].reshape(-1, window)
    envelope = 20 * np.log10(np.maximum(np.sqrt(np.mean(frames**2, axis=1)), 1) / full_scale)
    print(f"100 ms envelope: quietest {envelope.min():.1f} dBFS, loudest {envelope.max():.1f} dBFS, "
          f"range {envelope.max() - envelope.min():.1f} dB  (speech in a quiet room: > 20 dB)")
    for index, level in enumerate(envelope):
        bar = "#" * int(max(0, level + 90) / 2)
        print(f"  {index / 10:4.1f}s {level:6.1f} {bar}")

    spectrum = np.abs(np.fft.rfft(samples * np.hanning(len(samples))))
    freqs = np.fft.rfftfreq(len(samples), 1 / rate)
    bands = [(0, 300), (300, 3400), (3400, rate / 2)]
    energy = [np.sum(spectrum[(freqs >= lo) & (freqs < hi)] ** 2) for lo, hi in bands]
    total = sum(energy) or 1
    print("energy by band: " + ", ".join(
        f"{lo:.0f}-{hi:.0f} Hz {e / total * 100:.0f}%" for (lo, hi), e in zip(bands, energy)))
    print("(speech puts most energy in 300-3400 Hz; broadband noise spreads it evenly)")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--port", help="serial port, e.g. COM5 (auto-detected by default)")
    parser.add_argument("--out", default="capture.wav", help="output WAV path")
    args = parser.parse_args()

    port_name = args.port or find_port()
    print(f"Opening {port_name}...")
    with open_port(port_name) as port:
        time.sleep(1.5)
        port.reset_input_buffer()
        port.write(b"w")
        print("Speak now (5 seconds)...")
        pcm, rate, _ = read_recording(port, timeout_s=30)

    out = Path(args.out)
    save_wav(out, pcm, rate)
    print(f"Saved {out.resolve()}")
    analyze(pcm, rate)


if __name__ == "__main__":
    main()
