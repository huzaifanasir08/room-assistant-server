"""Serial monitor that also saves every ESP32 recording as a WAV you can play.

Use it instead of the Arduino Serial Monitor (close that first; only one program
can hold the port):

    python listen_monitor.py                  # auto-detect port, start listening
    python listen_monitor.py --port COM8 --no-listen

It turns on the firmware's "send recordings to PC" mode ('d') and makes sure
hands-free listening ('t', on at boot since firmware 0.8.0) is on, prints
everything the ESP32 prints, and saves each utterance
to the recordings folder as utterance_<time>.wav. Keys you type (t, s, m, x, ...)
are sent to the ESP32 as commands. Ctrl+C quits.
Requires: pyserial (pip install pyserial); firmware 0.3.1 or newer.
"""

import argparse
import math
import sys
import time
from datetime import datetime
from pathlib import Path

from capture_wav import BEGIN_MARKER, END_MARKER, find_port, open_port, save_wav

try:
    import msvcrt  # Windows: forward key presses to the ESP32
except ImportError:
    msvcrt = None

DEFAULT_OUT_DIR = Path(__file__).resolve().parents[3] / "recordings"


def describe(pcm: bytes) -> str:
    samples = memoryview(pcm).cast("h")
    if not samples:
        return "empty"
    peak = max(abs(value) for value in samples)
    rms = (sum(value * value for value in samples) / len(samples)) ** 0.5
    level = 20 * math.log10(max(rms, 1) / 32768)
    return f"{len(samples) / 16000:.1f} s, RMS {level:.1f} dBFS, peak {peak}"


def wait_for_reply(port, keyword: str, timeout_s: float = 3.0) -> str:
    """Prints device lines until one contains `keyword`; returns that line."""
    deadline = time.monotonic() + timeout_s
    while time.monotonic() < deadline:
        line = port.readline().decode("utf-8", errors="replace").rstrip()
        if line:
            print(line)
            if keyword in line:
                return line
    return ""


def enable(port, command: bytes, keyword: str, off_word: str) -> bool:
    """Sends a toggle command and makes sure it ends up on."""
    port.write(command)
    reply = wait_for_reply(port, keyword)
    if off_word in reply:
        port.write(command)
        reply = wait_for_reply(port, keyword)
    return bool(reply) and off_word not in reply


def receive_recording(port, header: str, out_dir: Path, rate_fallback: int = 16000) -> None:
    parts = header.split()
    size = int(parts[1])
    rate = int(parts[2]) if len(parts) > 2 else rate_fallback
    # The port's short timeout keeps the keyboard responsive, so read in a
    # loop until the whole recording has arrived.
    pcm = bytearray()
    deadline = time.monotonic() + 10
    while len(pcm) < size and time.monotonic() < deadline:
        pcm.extend(port.read(size - len(pcm)))
    pcm = bytes(pcm)
    if len(pcm) != size:
        print(f"[monitor] recording cut short ({len(pcm)} of {size} bytes), not saved")
        return
    port.read_until(END_MARKER, 64)

    out_dir.mkdir(parents=True, exist_ok=True)
    path = out_dir / f"utterance_{datetime.now():%Y%m%d_%H%M%S}.wav"
    save_wav(path, pcm, rate)
    print(f"[monitor] saved {path}  ({describe(pcm)})")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--port", help="serial port, e.g. COM8 (auto-detected by default)")
    parser.add_argument("--out-dir", type=Path, default=DEFAULT_OUT_DIR,
                        help=f"where to save WAVs (default {DEFAULT_OUT_DIR})")
    parser.add_argument("--no-listen", action="store_true",
                        help="do not start hands-free listening automatically")
    args = parser.parse_args()

    port_name = args.port or find_port()
    print(f"[monitor] opening {port_name}; recordings go to {args.out_dir}")
    with open_port(port_name) as port:
        port.timeout = 0.1
        time.sleep(1.5)
        port.reset_input_buffer()

        if not enable(port, b"d", "Sending recordings to the PC", "off"):
            sys.exit("[monitor] the ESP32 did not confirm 'd'. Is firmware 0.3.1+ running?")
        if not args.no_listen:
            enable(port, b"t", "Listening", "stopped")
        print("[monitor] type ESP32 commands (t, s, m, x, h...); Ctrl+C quits")

        try:
            while True:
                if msvcrt is not None:
                    while msvcrt.kbhit():
                        key = msvcrt.getwch()
                        if key.isprintable():
                            port.write(key.encode())

                line = port.readline()
                if not line:
                    continue
                if line.startswith(BEGIN_MARKER):
                    receive_recording(port, line.decode("ascii", errors="replace"), args.out_dir)
                    continue
                print(line.decode("utf-8", errors="replace").rstrip())
        except KeyboardInterrupt:
            print("\n[monitor] stopping; turning recording transfer off")
            port.write(b"d")
            time.sleep(0.3)


if __name__ == "__main__":
    main()
