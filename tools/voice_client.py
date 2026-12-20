"""Talk to the room assistant with your laptop microphone instead of the ESP32.

It uses the same API as the ESP32: each utterance is sent as 16 kHz mono
16-bit PCM to POST /api/v1/assistant/turn. The client prints what was heard and
the reply, then plays the spoken reply through the laptop speakers.

    python tools/voice_client.py                    # hands-free: just talk
    python tools/voice_client.py --push-to-talk     # Enter to start/stop
    python tools/voice_client.py --file some.wav    # send a WAV file once
    python tools/voice_client.py --esp              # play replies on the ESP32 speaker

The device ID and token are read from the repository's .env (or the
ROOM_ASSISTANT_DEVICE_ID / ROOM_ASSISTANT_DEVICE_TOKEN environment variables).
Each utterance is also saved as a WAV in the recordings folder next to the
repository, so you can hear exactly what was sent. Ctrl+C quits.
With --esp, the reply is played by the ESP32 (firmware 0.4.0+) instead: the
client tells it over USB which reply to fetch, and the ESP32 downloads the WAV
from the server over Wi-Fi and plays it on the MAX98357A speaker. Close the
Arduino Serial Monitor first; only one program can hold the port.
Requires: numpy, sounddevice (pip install numpy sounddevice); pyserial for --esp.
"""

import argparse
import io
import json
import os
import queue
import sys
import threading
import time
import urllib.error
import urllib.request
import wave
from datetime import datetime
from pathlib import Path

import numpy as np

REPO_ROOT = Path(__file__).resolve().parents[1]
DEFAULT_RECORDINGS = REPO_ROOT.parent / "recordings"
TARGET_RATE = 16000
MAX_TURN_BYTES = 960_000  # server limit: 30 s of 16 kHz s16le

BLOCK_SECONDS = 0.032
CALIBRATION_SECONDS = 1.0
THRESHOLD_ABOVE_FLOOR_DB = 10.0
MIN_THRESHOLD_DBFS = -50.0
START_SECONDS = 0.1      # this much loud audio starts an utterance
PREROLL_SECONDS = 0.3    # keep audio from just before the trigger
END_SILENCE_SECONDS = 0.8
MIN_SPEECH_SECONDS = 0.25
MAX_UTTERANCE_SECONDS = 15

ERROR_HINTS = {
    400: "the server rejected the audio (empty or odd byte count)",
    401: "device ID or token does not match the server .env",
    404: "conversation session expired",
    413: "recording is over the 30-second limit",
    415: "wrong Content-Type",
    422: "no usable speech was recognized",
    503: "assistant busy or models unavailable",
    504: "server model processing timed out",
}


# --------------------------------------------------------------- configuration

def read_env_file(path: Path) -> dict[str, str]:
    values = {}
    if path.is_file():
        for line in path.read_text(encoding="utf-8").splitlines():
            key, sep, value = line.partition("=")
            if sep and not key.strip().startswith("#"):
                values[key.strip()] = value.strip()
    return values


def device_credentials() -> tuple[str, str]:
    env_file = read_env_file(REPO_ROOT / ".env")
    device_id = os.environ.get("ROOM_ASSISTANT_DEVICE_ID") or env_file.get("ROOM_ASSISTANT_DEVICE_ID")
    token = os.environ.get("ROOM_ASSISTANT_DEVICE_TOKEN") or env_file.get("ROOM_ASSISTANT_DEVICE_TOKEN")
    if not device_id or not token:
        sys.exit("Device ID/token not found: set them in .env or the ROOM_ASSISTANT_* environment variables.")
    return device_id, token


# ----------------------------------------------------------------------- audio

def dbfs(rms: float) -> float:
    return 20 * np.log10(max(rms, 1e-9))


def resample_to_16k(samples: np.ndarray, rate: int) -> np.ndarray:
    """Low-pass then linearly resample float samples to 16 kHz."""
    if rate == TARGET_RATE:
        return samples
    if rate > TARGET_RATE:
        cutoff = 7600 / rate  # keep speech, block aliasing above 8 kHz
        taps = np.arange(-32, 33)
        kernel = 2 * cutoff * np.sinc(2 * cutoff * taps) * np.hamming(len(taps))
        samples = np.convolve(samples, kernel / kernel.sum(), mode="same")
    positions = np.arange(int(len(samples) * TARGET_RATE / rate)) * rate / TARGET_RATE
    return np.interp(positions, np.arange(len(samples)), samples)


def to_pcm16(samples: np.ndarray) -> bytes:
    return (np.clip(samples, -1.0, 1.0) * 32767).astype("<i2").tobytes()


def save_wav(path: Path, pcm: bytes, rate: int = TARGET_RATE) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    with wave.open(str(path), "wb") as wav_file:
        wav_file.setnchannels(1)
        wav_file.setsampwidth(2)
        wav_file.setframerate(rate)
        wav_file.writeframes(pcm)


def load_wav_as_pcm16(path: Path) -> bytes:
    with wave.open(str(path), "rb") as wav_file:
        rate, channels, width = wav_file.getframerate(), wav_file.getnchannels(), wav_file.getsampwidth()
        frames = wav_file.readframes(wav_file.getnframes())
    if width != 2:
        sys.exit(f"{path} must be 16-bit PCM (it is {width * 8}-bit).")
    samples = np.frombuffer(frames, "<i2").astype(np.float64) / 32768
    if channels > 1:
        samples = samples.reshape(-1, channels).mean(axis=1)
    return to_pcm16(resample_to_16k(samples, rate))


def play_wav(data: bytes) -> None:
    import sounddevice as sd

    with wave.open(io.BytesIO(data), "rb") as wav_file:
        rate = wav_file.getframerate()
        samples = np.frombuffer(wav_file.readframes(wav_file.getnframes()), "<i2")
    sd.play(samples.astype(np.float32) / 32768, rate)
    sd.wait()


class Microphone:
    """Streams mono float blocks from the default input device."""

    def __init__(self, device=None):
        import sounddevice as sd

        info = sd.query_devices(device, kind="input")
        self.rate = int(info["default_samplerate"])
        self.name = info["name"]
        self.block = int(self.rate * BLOCK_SECONDS)
        self.blocks: queue.Queue = queue.Queue()
        self.stream = sd.InputStream(device=device, samplerate=self.rate, channels=1,
                                     dtype="float32", blocksize=self.block,
                                     callback=self._on_audio)

    def _on_audio(self, data, frames, time_info, status):
        self.blocks.put(data[:, 0].copy())

    def __enter__(self):
        self.stream.start()
        return self

    def __exit__(self, *exc):
        self.stream.stop()
        self.stream.close()

    def drain(self) -> None:
        while not self.blocks.empty():
            self.blocks.get_nowait()

    def next_block(self) -> np.ndarray:
        return self.blocks.get()


def calibrate(mic: Microphone) -> float:
    print("Measuring room noise for 1 s, stay quiet...")
    mic.drain()
    levels = [np.sqrt(np.mean(mic.next_block() ** 2))
              for _ in range(int(CALIBRATION_SECONDS / BLOCK_SECONDS))]
    floor_db = dbfs(float(np.mean(levels)))
    threshold_db = max(floor_db + THRESHOLD_ABOVE_FLOOR_DB, MIN_THRESHOLD_DBFS)
    print(f"Noise floor {floor_db:.1f} dBFS, speech threshold {threshold_db:.1f} dBFS.")
    return 10 ** (threshold_db / 20)


def listen_for_utterance(mic: Microphone, threshold: float) -> np.ndarray | None:
    """Waits for speech, records until a pause, returns float samples at mic rate."""
    start_blocks = max(1, round(START_SECONDS / BLOCK_SECONDS))
    preroll_blocks = round(PREROLL_SECONDS / BLOCK_SECONDS)
    end_blocks = round(END_SILENCE_SECONDS / BLOCK_SECONDS)
    min_voiced = round(MIN_SPEECH_SECONDS / BLOCK_SECONDS)
    max_blocks = round(MAX_UTTERANCE_SECONDS / BLOCK_SECONDS)

    preroll: list[np.ndarray] = []
    loud_run = 0
    while True:
        block = mic.next_block()
        preroll = (preroll + [block])[-preroll_blocks:]
        loud_run = loud_run + 1 if np.sqrt(np.mean(block ** 2)) >= threshold else 0
        if loud_run >= start_blocks:
            break

    print("Heard speech, recording...")
    captured = list(preroll)
    voiced, silent = loud_run, 0
    while silent < end_blocks and len(captured) < max_blocks:
        block = mic.next_block()
        captured.append(block)
        if np.sqrt(np.mean(block ** 2)) >= threshold:
            voiced, silent = voiced + 1, 0
        else:
            silent += 1

    if voiced < min_voiced:
        print("Too short, ignored.")
        return None
    return np.concatenate(captured)


def record_push_to_talk(mic: Microphone) -> np.ndarray:
    input("Press Enter and speak...")
    mic.drain()
    print("Recording. Press Enter to stop.")
    captured: list[np.ndarray] = []
    stop = threading.Event()
    threading.Thread(target=lambda: (input(), stop.set()), daemon=True).start()
    while not stop.is_set() and len(captured) * BLOCK_SECONDS < 30:
        try:
            captured.append(mic.blocks.get(timeout=0.1))
        except queue.Empty:
            pass
    return np.concatenate(captured) if captured else np.zeros(0)


# ------------------------------------------------------------------------- API

class AssistantClient:
    def __init__(self, base_url: str, device_id: str, token: str):
        self.base_url = base_url.rstrip("/")
        self.headers = {"Authorization": f"Bearer {token}", "X-Device-ID": device_id}
        self.session_id: str | None = None

    def _request(self, method: str, path: str, body: bytes | None = None,
                 extra: dict[str, str] | None = None, timeout: float = 180) -> tuple[int, bytes]:
        request = urllib.request.Request(self.base_url + path, data=body, method=method,
                                         headers={**self.headers, **(extra or {})})
        try:
            with urllib.request.urlopen(request, timeout=timeout) as response:
                return response.status, response.read()
        except urllib.error.HTTPError as error:
            return error.code, error.read()

    def turn(self, pcm: bytes) -> dict | None:
        headers = {"Content-Type": "application/octet-stream"}
        if self.session_id:
            headers["X-Session-ID"] = self.session_id
        status, body = self._request("POST", "/api/v1/assistant/turn", pcm, headers)
        if status == 404 and self.session_id:
            self.session_id = None  # session expired: start a new conversation
            return self.turn(pcm)
        if status != 200:
            detail = body.decode("utf-8", errors="replace")[:300]
            print(f"HTTP {status}: {ERROR_HINTS.get(status, 'unexpected error')}. {detail}")
            return None
        result = json.loads(body)
        self.session_id = result.get("session_id")
        return result

    def reply_audio(self, result: dict) -> bytes | None:
        status, body = self._request("GET", result["audio"]["url"], timeout=60)
        return body if status == 200 else None


# ------------------------------------------------------------- ESP32 speaker

class EspSpeaker:
    """Asks the ESP32 over USB serial to download and play a reply."""

    def __init__(self, port_name: str):
        sys.path.insert(0, str(REPO_ROOT / "firmware" / "tools"))
        from capture_wav import find_port, open_port

        name = find_port() if port_name == "auto" else port_name
        self.port = open_port(name)
        self.port.timeout = 0.2
        self.lines: queue.Queue = queue.Queue()
        print(f"ESP32 speaker on {name}.")
        threading.Thread(target=self._read_lines, daemon=True).start()

    def _read_lines(self) -> None:
        while True:
            try:
                raw = self.port.readline()
            except Exception:
                return
            if raw:
                text = raw.decode("utf-8", errors="replace").rstrip()
                if "/api/v1/devices/" not in text:  # hide heartbeat chatter
                    print(f"[esp] {text}")
                self.lines.put(text)

    def _send(self, line: str) -> None:
        while not self.lines.empty():
            self.lines.get_nowait()
        self.port.write(f"{line}\n".encode("utf-8"))

    def voice_command(self, text: str, timeout_s: float = 5) -> str | None:
        """Lets the ESP32 check the recognized text against its fixed relay
        phrases. Returns "executed", "ambiguous", "none", or None if the ESP32
        did not answer (firmware older than 0.5.0)."""
        clean = " ".join(text.split())[:200]
        self._send(f"V{clean}")
        deadline = time.monotonic() + timeout_s
        while time.monotonic() < deadline:
            try:
                line = self.lines.get(timeout=0.5)
            except queue.Empty:
                continue
            if line.startswith("Command executed"):
                return "executed"
            if line.startswith("Ambiguous command"):
                return "ambiguous"
            if line.startswith("No voice command"):
                return "none"
        print("The ESP32 did not answer the voice command check (firmware 0.5.0+ needed).")
        return None

    def play(self, audio_path: str, timeout_s: float = 120) -> bool:
        self._send(f"P{audio_path}")
        sent_at = time.monotonic()
        acknowledged = False
        while time.monotonic() - sent_at < timeout_s:
            try:
                line = self.lines.get(timeout=0.5)
            except queue.Empty:
                if not acknowledged and time.monotonic() - sent_at > 8:
                    print("The ESP32 did not respond. Is firmware 0.4.0+ running and Wi-Fi connected?")
                    return False
                continue
            if "Downloading reply audio" in line or "Playing reply" in line:
                acknowledged = True
            if "Playback done" in line:
                return True
            if "Playback failed" in line:
                return False
        print("Timed out waiting for the ESP32 to finish playing.")
        return False

    def beep(self) -> None:
        self.port.write(b"b")


# ------------------------------------------------------------------------ main

def handle_utterance(client: AssistantClient, pcm: bytes, args, esp: "EspSpeaker | None" = None) -> None:
    seconds = len(pcm) / 2 / TARGET_RATE
    if len(pcm) > MAX_TURN_BYTES:
        print(f"Recording is {seconds:.1f} s; the server accepts at most 30 s.")
        return
    if args.save_dir:
        path = Path(args.save_dir) / f"laptop_{datetime.now():%Y%m%d_%H%M%S}.wav"
        save_wav(path, pcm)
        print(f"Saved {path} ({seconds:.1f} s)")

    print(f"Sending {seconds:.1f} s to the assistant...")
    started = time.monotonic()
    result = client.turn(pcm)
    if result is None:
        return
    print("----------------------------------------")
    print(f'You said:   "{result["recognized_text"]}"')
    # Device commands are matched on the ESP32 against fixed phrases; the
    # language model's reply is ignored for them (it knows nothing about relays).
    if esp is not None and esp.voice_command(result["recognized_text"]) in ("executed", "ambiguous"):
        print(f"({time.monotonic() - started:.1f} s)")
        return
    print(f"Assistant:  {result['assistant_text']}")
    print(f"({time.monotonic() - started:.1f} s)")
    print("----------------------------------------")
    if esp is not None:
        esp.play(result["audio"]["url"])
    elif not args.no_play:
        audio = client.reply_audio(result)
        if audio:
            play_wav(audio)


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--url", default="http://127.0.0.1:8088",
                        help="server base URL (default: the local Docker server)")
    parser.add_argument("--push-to-talk", action="store_true", help="press Enter to start and stop")
    parser.add_argument("--file", type=Path, help="send this WAV file once instead of using the mic")
    parser.add_argument("--no-play", action="store_true", help="do not play the spoken reply")
    parser.add_argument("--esp", nargs="?", const="auto", metavar="PORT",
                        help="play replies on the ESP32 speaker (port auto-detected, or e.g. COM8)")
    parser.add_argument("--save-dir", default=str(DEFAULT_RECORDINGS),
                        help="where to save each utterance as WAV ('' to disable)")
    parser.add_argument("--input-device", help="microphone name or index (default: system default)")
    args = parser.parse_args()

    device_id, token = device_credentials()
    client = AssistantClient(args.url, device_id, token)
    esp = EspSpeaker(args.esp) if args.esp else None
    if esp is not None:
        time.sleep(1.0)  # let the port settle before the first command

    if args.file:
        handle_utterance(client, load_wav_as_pcm16(args.file), args, esp)
        return

    device = int(args.input_device) if args.input_device and args.input_device.isdigit() else args.input_device
    with Microphone(device) as mic:
        print(f"Microphone: {mic.name} ({mic.rate} Hz). Server: {args.url}. Ctrl+C quits.")
        threshold = None if args.push_to_talk else calibrate(mic)
        try:
            while True:
                if args.push_to_talk:
                    samples = record_push_to_talk(mic)
                else:
                    print("Listening...")
                    samples = listen_for_utterance(mic, threshold)
                if samples is None or len(samples) == 0:
                    continue
                pcm = to_pcm16(resample_to_16k(samples.astype(np.float64), mic.rate))
                handle_utterance(client, pcm, args, esp)
                mic.drain()  # skip audio captured while waiting (e.g. the reply playing)
        except KeyboardInterrupt:
            print("\nBye.")


if __name__ == "__main__":
    main()
