"""Talk to the room assistant with your laptop microphone instead of the ESP32.

It uses the same API as the ESP32: each utterance is sent as 16 kHz mono
16-bit PCM to POST /api/v1/assistant/turn. The client prints what was heard and
the reply, then plays the spoken reply through the laptop speakers.

    python tools/voice_client.py                    # say "Alexa", then talk
    python tools/voice_client.py --always-listen    # no wake word: just talk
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

Wake word: the client sleeps until it hears the wake word (openWakeWord, run
locally). It then answers every question until you say "go to sleep" (or
"goodbye", "stop listening", "good night"), or after 60 s without speech.
While it is thinking you can just ask something else; while it is speaking,
say the wake word to interrupt it. The wake word is "Hi Neura" once
tools/hi_neura.onnx exists (see tools/wakeword/TRAINING.md), else "Alexa".

Requires: numpy, sounddevice, scipy, openwakeword
(pip install numpy sounddevice scipy openwakeword); pyserial for --esp.
"""

import argparse
import io
import json
import os
import queue
import re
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


def play_wav(data: bytes, should_stop=None) -> None:
    """Plays a WAV on the laptop speakers; stops early once should_stop() is true."""
    import sounddevice as sd

    with wave.open(io.BytesIO(data), "rb") as wav_file:
        rate = wav_file.getframerate()
        samples = np.frombuffer(wav_file.readframes(wav_file.getnframes()), "<i2")
    sd.play(samples.astype(np.float32) / 32768, rate)
    if should_stop is None:
        sd.wait()
        return
    stream = sd.get_stream()
    while stream.active:
        if should_stop():
            stop_laptop_playback()
            return
        time.sleep(0.03)


def stop_laptop_playback() -> None:
    """Cuts playback off at once. (sd.stop() first plays out the buffered
    audio, which took about a second on Windows.)"""
    import sounddevice as sd

    try:
        sd.get_stream().abort()
    except RuntimeError:
        pass  # nothing has been played yet


def beep(frequency: float = 880, seconds: float = 0.12) -> None:
    """Short confirmation tone on the laptop speakers (does not block)."""
    import sounddevice as sd

    rate = 22050
    t = np.arange(int(rate * seconds)) / rate
    fade = np.minimum(1, np.minimum(t, seconds - t) * 100)
    sd.play((0.3 * np.sin(2 * np.pi * frequency * t) * fade).astype(np.float32), rate)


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
        if status == 409:
            return None  # replaced by a newer question; nothing to report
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
        # One command/response exchange at a time; stop() bypasses it on purpose.
        self.exchange = threading.Lock()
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
        with self.exchange:
            return self._voice_command(text, timeout_s)

    def _voice_command(self, text: str, timeout_s: float) -> str | None:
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
        with self.exchange:
            return self._play(audio_path, timeout_s)

    def stop(self) -> None:
        """Interrupts the reply that is playing (firmware 0.7.0+)."""
        self.port.write(b"S")

    def _play(self, audio_path: str, timeout_s: float) -> bool:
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
            if "Playback done" in line or "Playback stopped" in line or "Nothing playing" in line:
                return True
            if "Playback failed" in line:
                return False
        print("Timed out waiting for the ESP32 to finish playing.")
        return False



# ------------------------------------------------------------------- wake word

DEFAULT_CUSTOM_WAKE_MODEL = Path(__file__).resolve().parent / "hi_neura.onnx"
WAKE_THRESHOLD = 0.7  # "Alexa" scores ~1.0; "Alex said..." scored 0.63 in tests
WAKE_COOLDOWN_SECONDS = 1.5
WAKE_FRAME = 1280  # openWakeWord takes 80 ms frames of 16 kHz int16 audio
# A wake phrase Whisper may have transcribed at the start of the question.
WAKE_PREFIX = re.compile(
    r"^\W*(alexa|(hi|hey|high|hay|hai)\W+(neura|nura|nora|neural|newra|noora|neera))\b\W*",
    re.IGNORECASE,
)


class WakeWordDetector:
    """openWakeWord running locally on the microphone stream."""

    def __init__(self, model: str):
        try:
            import openwakeword
            from openwakeword.model import Model
            from openwakeword.utils import download_models
        except ImportError:
            sys.exit("The wake word needs openWakeWord: python -m pip install openwakeword")

        if model.lower().endswith(".onnx"):
            path = Path(model)
            if not path.is_file():
                sys.exit(f"Wake word model not found: {path}")
            self.name = "Hi Neura" if path.name == DEFAULT_CUSTOM_WAKE_MODEL.name else path.stem
            self.model = Model(wakeword_models=[str(path)], inference_framework="onnx")
        else:
            available = [p for p in openwakeword.get_pretrained_model_paths("onnx")
                         if model.replace(" ", "_") in Path(p).name]
            if not available or not all(Path(p).is_file() for p in available):
                print(f"Downloading the '{model}' wake word model (one time)...")
                download_models([model.replace(" ", "_")])
            self.name = model.replace("_", " ").title()
            self.model = Model(wakeword_models=[model], inference_framework="onnx")
        self.pending = np.zeros(0, dtype=np.int16)
        self.quiet_until = 0.0

    def feed(self, samples_16k: np.ndarray) -> bool:
        """Takes float samples at 16 kHz; returns True once per detection."""
        pcm = (np.clip(samples_16k, -1, 1) * 32767).astype(np.int16)
        self.pending = np.concatenate([self.pending, pcm])
        detected = False
        while len(self.pending) >= WAKE_FRAME:
            frame, self.pending = self.pending[:WAKE_FRAME], self.pending[WAKE_FRAME:]
            scores = self.model.predict(frame)
            if max(scores.values()) >= WAKE_THRESHOLD and time.monotonic() >= self.quiet_until:
                self.quiet_until = time.monotonic() + WAKE_COOLDOWN_SECONDS
                self.model.reset()
                detected = True
        return detected


class StreamResampler:
    """Resamples mic blocks to 16 kHz for the wake word detector."""

    def __init__(self, rate: int):
        from math import gcd

        divisor = gcd(rate, TARGET_RATE)
        self.up, self.down = TARGET_RATE // divisor, rate // divisor

    def __call__(self, block: np.ndarray) -> np.ndarray:
        if self.up == self.down:
            return block
        from scipy.signal import resample_poly

        return resample_poly(block, self.up, self.down)


def strip_wake_phrase(text: str) -> str:
    return WAKE_PREFIX.sub("", text).strip() or text.strip()


SLEEP_PHRASES = (("go", "to", "sleep"), ("sleep", "now"), ("stop", "listening"),
                 ("good", "night"), ("good", "bye"))
SLEEP_WORDS = {"goodbye", "bye", "sleep", "goodnight"}
NOT_A_COMMAND = {"dont", "not", "never", "no", "cant", "wont", "is", "are", "did", "do",
                 "does", "why", "when", "how", "what", "who", "if", "should", "can"}


def is_sleep_command(text: str) -> bool:
    """Fixed phrases only; questions and negations never put it to sleep."""
    words = re.findall(r"[a-z]+", text.lower().replace("'", ""))
    if not words or len(words) > 6 or NOT_A_COMMAND & set(words):
        return False
    for phrase in SLEEP_PHRASES:
        for i in range(len(words) - len(phrase) + 1):
            if tuple(words[i:i + len(phrase)]) == phrase:
                return True
    return len(words) <= 3 and bool(SLEEP_WORDS & set(words))


# ----------------------------------------------------------- listening states

class UtteranceDetector:
    """Energy-based speech detector, fed one mic block at a time."""

    def __init__(self, threshold: float):
        self.threshold = threshold
        self.start_blocks = max(1, round(START_SECONDS / BLOCK_SECONDS))
        self.preroll_blocks = round(PREROLL_SECONDS / BLOCK_SECONDS)
        self.end_blocks = round(END_SILENCE_SECONDS / BLOCK_SECONDS)
        self.min_voiced = round(MIN_SPEECH_SECONDS / BLOCK_SECONDS)
        self.max_blocks = round(MAX_UTTERANCE_SECONDS / BLOCK_SECONDS)
        self.reset()

    def reset(self) -> None:
        self.preroll: list[np.ndarray] = []
        self.loud_run = 0
        self.captured: list[np.ndarray] | None = None
        self.voiced = 0
        self.silent = 0

    @property
    def active(self) -> bool:
        return self.captured is not None

    def feed(self, block: np.ndarray) -> np.ndarray | None:
        """Returns the samples of a finished utterance, else None."""
        loud = np.sqrt(np.mean(block ** 2)) >= self.threshold
        if self.captured is None:
            self.preroll = (self.preroll + [block])[-self.preroll_blocks:]
            self.loud_run = self.loud_run + 1 if loud else 0
            if self.loud_run >= self.start_blocks:
                self.captured, self.voiced, self.silent = list(self.preroll), self.loud_run, 0
                print("Heard speech, recording...")
            return None

        self.captured.append(block)
        self.voiced, self.silent = (self.voiced + 1, 0) if loud else (self.voiced, self.silent + 1)
        if self.silent < self.end_blocks and len(self.captured) < self.max_blocks:
            return None
        captured, voiced = self.captured, self.voiced
        self.reset()
        if voiced < self.min_voiced:
            print("Too short, ignored.")
            return None
        return np.concatenate(captured)


class TurnManager:
    """Runs each question in a worker thread so the microphone never stops.

    Starting a new turn (or interrupting) bumps a generation counter: older
    workers notice and drop their results, and the server cancels the older
    request itself (HTTP 409)."""

    def __init__(self, client: AssistantClient, args, esp: "EspSpeaker | None", on_sleep):
        self.client, self.args, self.esp, self.on_sleep = client, args, esp, on_sleep
        self.lock = threading.Lock()
        self.generation = 0
        self.phase = "idle"  # idle, thinking or speaking

    def current_phase(self) -> str:
        with self.lock:
            return self.phase

    def start(self, pcm: bytes) -> None:
        was_speaking = self._new_generation("thinking")
        if was_speaking:
            self._stop_playback()
        threading.Thread(target=self._run, args=(self.generation, pcm), daemon=True).start()

    def interrupt(self) -> None:
        if self._new_generation("idle"):
            self._stop_playback()

    def _new_generation(self, phase: str) -> bool:
        with self.lock:
            self.generation += 1
            was_speaking = self.phase == "speaking"
            self.phase = phase
            return was_speaking

    def _stop_playback(self) -> None:
        if self.esp is not None:
            self.esp.stop()
        else:
            stop_laptop_playback()

    def _is_current(self, generation: int) -> bool:
        with self.lock:
            return generation == self.generation

    def _set_phase(self, generation: int, phase: str) -> None:
        with self.lock:
            if generation == self.generation:
                self.phase = phase

    def _run(self, generation: int, pcm: bytes) -> None:
        try:
            self._answer(generation, pcm)
        finally:
            self._set_phase(generation, "idle")

    def _answer(self, generation: int, pcm: bytes) -> None:
        started = time.monotonic()
        result = self.client.turn(pcm)
        if result is None or not self._is_current(generation):
            return
        text = strip_wake_phrase(result["recognized_text"])
        print("----------------------------------------")
        print(f'You said:   "{text}"')
        if is_sleep_command(text):
            self.on_sleep()
            return
        if self.esp is not None and self.esp.voice_command(text) in ("executed", "ambiguous"):
            print(f"({time.monotonic() - started:.1f} s)")
            return
        print(f"Assistant:  {result['assistant_text']}")
        print(f"({time.monotonic() - started:.1f} s)")
        print("----------------------------------------")
        if self.args.no_play or not self._is_current(generation):
            return
        audio = None if self.esp is not None else self.client.reply_audio(result)
        self._set_phase(generation, "speaking")
        if not self._is_current(generation):
            return
        if self.esp is not None:
            self.esp.play(result["audio"]["url"])
        elif audio:
            play_wav(audio, should_stop=lambda: not self._is_current(generation))


def run_listening_loop(mic: "Microphone", threshold: float, turns: TurnManager,
                       wake: WakeWordDetector | None, awake_seconds: float,
                       sleep_requested: threading.Event) -> None:
    """Sleeping: only the wake word counts. Awake: every utterance is a question.
    While the assistant thinks, a new utterance replaces the question; while it
    speaks, only the wake word interrupts (its own voice would trigger the
    speech detector)."""
    detector = UtteranceDetector(threshold)
    resample = StreamResampler(mic.rate)
    awake = wake is None
    awake_until = 0.0
    ignore_until = 0.0  # skip our own confirmation beep

    def announce_sleep() -> None:
        print(f'Sleeping. Say "{wake.name}" to wake me.')

    if wake is not None:
        announce_sleep()
    else:
        print("Listening (no wake word)...")

    while True:
        block = mic.next_block()
        now = time.monotonic()
        heard_wake = wake is not None and wake.feed(resample(block))
        phase = turns.current_phase()

        if heard_wake:
            if phase != "idle":
                turns.interrupt()
                print("(interrupted)")
            awake, awake_until = True, now + awake_seconds
            detector.reset()
            beep(880)
            ignore_until = now + 0.3
            print("Awake: listening...")
            continue

        if sleep_requested.is_set():
            sleep_requested.clear()
            awake = wake is None
            detector.reset()
            if wake is not None:
                beep(440, 0.2)
                ignore_until = now + 0.4
                announce_sleep()
            continue

        if not awake or now < ignore_until:
            continue
        if phase == "speaking":
            detector.reset()
            awake_until = now + awake_seconds
            continue

        samples = detector.feed(block)
        if detector.active or phase == "thinking":
            awake_until = now + awake_seconds
        if samples is not None:
            awake_until = now + awake_seconds
            if phase == "thinking":
                print("(new question replaces the previous one)")
            pcm = to_pcm16(resample_to_16k(samples.astype(np.float64), mic.rate))
            if len(pcm) <= MAX_TURN_BYTES:
                save_recording(turns.args, pcm)
                print("Thinking...")
                turns.start(pcm)
            continue

        if wake is not None and phase == "idle" and not detector.active and now > awake_until:
            awake = False
            beep(440, 0.2)
            ignore_until = now + 0.4
            print(f"No speech for {awake_seconds:.0f} s.")
            announce_sleep()


def save_recording(args, pcm: bytes) -> None:
    if args.save_dir:
        path = Path(args.save_dir) / f"laptop_{datetime.now():%Y%m%d_%H%M%S}.wav"
        save_wav(path, pcm)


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
    parser.add_argument("--wake-model",
                        help="wake word: a prebuilt name (alexa, hey_mycroft, ...) or a custom .onnx "
                             "(default: tools/hi_neura.onnx if present, else alexa)")
    parser.add_argument("--always-listen", action="store_true",
                        help="no wake word: answer everything that sounds like speech")
    parser.add_argument("--awake-seconds", type=float, default=60,
                        help="go back to sleep after this long without speech (default 60)")
    args = parser.parse_args()

    device_id, token = device_credentials()
    client = AssistantClient(args.url, device_id, token)
    esp = EspSpeaker(args.esp) if args.esp else None
    if esp is not None:
        time.sleep(1.0)  # let the port settle before the first command

    if args.file:
        handle_utterance(client, load_wav_as_pcm16(args.file), args, esp)
        return

    wake = None
    if not args.push_to_talk and not args.always_listen:
        default_model = str(DEFAULT_CUSTOM_WAKE_MODEL) if DEFAULT_CUSTOM_WAKE_MODEL.is_file() else "alexa"
        wake = WakeWordDetector(args.wake_model or default_model)
        print(f'Wake word: "{wake.name}".')

    device = int(args.input_device) if args.input_device and args.input_device.isdigit() else args.input_device
    with Microphone(device) as mic:
        print(f"Microphone: {mic.name} ({mic.rate} Hz). Server: {args.url}. Ctrl+C quits.")
        try:
            if args.push_to_talk:
                while True:
                    samples = record_push_to_talk(mic)
                    if len(samples) > 0:
                        pcm = to_pcm16(resample_to_16k(samples.astype(np.float64), mic.rate))
                        handle_utterance(client, pcm, args, esp)
            threshold = calibrate(mic)
            sleep_requested = threading.Event()
            turns = TurnManager(client, args, esp, on_sleep=sleep_requested.set)
            run_listening_loop(mic, threshold, turns, wake, args.awake_seconds, sleep_requested)
        except KeyboardInterrupt:
            print("\nBye.")


if __name__ == "__main__":
    main()
