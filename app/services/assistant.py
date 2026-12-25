import asyncio
import io
import json
import logging
import re
import shutil
import tempfile
import threading
import time
import wave
from collections import OrderedDict
from dataclasses import dataclass
from pathlib import Path
from typing import Any, Literal
from uuid import UUID, uuid4

import httpx

from app.config import Settings
from app.core import adpcm

logger = logging.getLogger(__name__)

MAX_SESSION_COUNT = 128
MAX_SESSION_MESSAGES = 8
MAX_SESSION_HISTORY_CHARACTERS = 1500
MAX_TRANSCRIPT_CHARACTERS = 3000
MAX_ASSISTANT_CHARACTERS = 320
MAX_AUDIO_CACHE_ITEMS = 16
MAX_AUDIO_CACHE_BYTES = 16 * 1024 * 1024
SESSION_IDLE_SECONDS = 30 * 60
AUDIO_CACHE_SECONDS = 5 * 60
SYSTEM_PROMPT = (
    "You are a concise, helpful English-language voice assistant. "
    "Answer directly in at most two short sentences and 40 words. "
    "Do not repeat or rephrase the user's question. "
    "Answer clearly and briefly. Do not claim to control devices or access "
    "live information. If unsure, say so."
)


# A wake phrase as Whisper tends to spell it: "Alexa" until the custom
# "Hi Neura" wake word is trained, which Whisper spells several ways.
WAKE_PHRASE = re.compile(
    r"\b(alexa|(hi|hey|high|hay|hai)\W+(neura|nura|nora|neural|newra|noora|neera))\b\W*",
    re.IGNORECASE,
)
MAX_WORDS_BEFORE_WAKE_PHRASE = 3  # "okay so Alexa, ..." still counts
WakeWordMode = Literal["off", "required", "optional"]
# "wav": Piper's 16-bit PCM WAV as is. "ima-adpcm": resampled to 16 kHz and
# IMA ADPCM-encoded (a quarter of the size), for the ESP32's slow link.
ReplyAudioFormat = Literal["wav", "ima-adpcm"]


def split_wake_phrase(transcript: str) -> tuple[bool, str]:
    """Returns whether a wake phrase opens the transcript and the text after it.

    A wake phrase later in a sentence ("tell me about Alexa devices") does not
    count.
    """
    match = WAKE_PHRASE.search(transcript)
    if match is None:
        return False, transcript
    if len(re.findall(r"\w+", transcript[: match.start()])) > MAX_WORDS_BEFORE_WAKE_PHRASE:
        return False, transcript
    return True, transcript[match.end():].strip()


class AssistantBusyError(Exception):
    pass


class AssistantSupersededError(Exception):
    """A newer turn from the same device replaced this one."""


class AssistantModelUnavailableError(Exception):
    pass


class AssistantTimeoutError(Exception):
    pass


class AssistantSessionNotFoundError(Exception):
    pass


class AssistantNoSpeechError(Exception):
    pass


# Piper voices stay loaded between turns; loading one takes longer than
# synthesizing a short reply. The lock also serializes synthesis, because a
# cancelled turn's synthesis thread may still be finishing.
_voices: dict[str, Any] = {}
_voice_lock = threading.Lock()


def _load_voice(model_path: Path, config_path: Path) -> Any:
    voice = _voices.get(str(model_path))
    if voice is None:
        from piper_tts import PiperVoice

        voice = PiperVoice.load(model_path, config_path=config_path)
        _voices[str(model_path)] = voice
    return voice


def _synthesize_wav(model_path: Path, config_path: Path, text: str) -> bytes:
    with _voice_lock:
        voice = _load_voice(model_path, config_path)
        output = io.BytesIO()
        with wave.open(output, "wb") as wav_file:
            voice.synthesize_wav(text, wav_file)
        return output.getvalue()


def _wav_to_ima_adpcm(wav_data: bytes) -> bytes:
    with wave.open(io.BytesIO(wav_data), "rb") as wav_file:
        source_rate_hz = wav_file.getframerate()
        pcm = wav_file.readframes(wav_file.getnframes())
    pcm = adpcm.resample(pcm, source_rate_hz, adpcm.SAMPLE_RATE_HZ)
    return adpcm.ima_adpcm_wav(
        adpcm.encode_blocks(pcm), len(pcm) // 2, adpcm.SAMPLE_RATE_HZ
    )


def preload_voice(settings: Settings) -> None:
    """Loads the configured Piper voice so the first turn is not slowed down."""
    model_path = Path(settings.piper_model_path)
    config_path = Path(f"{model_path}.json")
    if not model_path.is_file() or not config_path.is_file():
        logger.warning("speech voice not preloaded: model files are missing")
        return
    started_at = time.monotonic()
    with _voice_lock:
        _load_voice(model_path, config_path)
    logger.info(
        "speech voice loaded in %d ms", int((time.monotonic() - started_at) * 1000)
    )


@dataclass
class _Session:
    device_id: str
    messages: list[dict[str, str]]
    last_access: float


SampleFormat = Literal["pcm_s16le", "ima_adpcm"]


@dataclass
class CachedAudio:
    data: bytes
    sample_rate_hz: int
    sample_format: SampleFormat = "pcm_s16le"


@dataclass
class _CachedAudio:
    device_id: str
    data: bytes
    sample_rate_hz: int
    sample_format: SampleFormat
    expires_at: float


class AssistantService:
    def __init__(self, settings: Settings) -> None:
        self.settings = settings
        self._processing_lock = asyncio.Lock()
        self._current_turn: asyncio.Task[dict[str, Any]] | None = None
        self._current_device: str | None = None
        self._turn_generation = 0
        self._sessions: OrderedDict[str, _Session] = OrderedDict()
        self._audio: OrderedDict[str, _CachedAudio] = OrderedDict()
        self._audio_bytes = 0

    async def process_turn(
        self,
        *,
        device_id: str,
        audio: bytes,
        requested_session_id: UUID | None,
        wake_word: WakeWordMode = "off",
        reply_format: ReplyAudioFormat = "wav",
    ) -> dict[str, Any]:
        # One turn at a time. A new turn from the device that owns the running
        # turn replaces it (the user asked something else); any other device
        # is told to retry.
        if self._processing_lock.locked() and device_id != self._current_device:
            raise AssistantBusyError
        self._turn_generation += 1
        generation = self._turn_generation
        if self._current_turn is not None and not self._current_turn.done():
            logger.info("assistant turn superseded by a newer turn")
            self._current_turn.cancel()

        async with self._processing_lock:
            if generation != self._turn_generation:
                raise AssistantSupersededError
            turn = asyncio.create_task(
                self._run_turn(
                    device_id=device_id,
                    audio=audio,
                    requested_session_id=requested_session_id,
                    wake_word=wake_word,
                    reply_format=reply_format,
                )
            )
            self._current_turn = turn
            self._current_device = device_id
            try:
                return await turn
            except asyncio.CancelledError:
                current = asyncio.current_task()
                if turn.cancelled() and (current is None or not current.cancelling()):
                    raise AssistantSupersededError from None
                turn.cancel()
                raise
            finally:
                self._current_turn = None
                self._current_device = None

    async def _run_turn(
        self,
        *,
        device_id: str,
        audio: bytes,
        requested_session_id: UUID | None,
        wake_word: WakeWordMode = "off",
        reply_format: ReplyAudioFormat = "wav",
    ) -> dict[str, Any]:
        session_id, history = self._get_history(device_id, requested_session_id)
        started_at = time.monotonic()
        transcript = await self._transcribe(audio)
        transcription_ms = int((time.monotonic() - started_at) * 1000)
        if not transcript:
            raise AssistantNoSpeechError
        if len(transcript) > MAX_TRANSCRIPT_CHARACTERS:
            raise AssistantNoSpeechError

        if wake_word != "off":
            heard_wake_phrase, question = split_wake_phrase(transcript)
            status = None
            if wake_word == "required" and not heard_wake_phrase:
                status = "no_wake_word"
            elif heard_wake_phrase and not question:
                status = "wake_word_only"
            if status is not None:
                logger.info(
                    "assistant turn ended status=%s transcription_ms=%d",
                    status,
                    transcription_ms,
                )
                return {"processing_status": status, "recognized_text": transcript}
            transcript = question

        started_at = time.monotonic()
        assistant_text = await self._generate_response(history, transcript)
        generation_ms = int((time.monotonic() - started_at) * 1000)
        if not assistant_text:
            raise AssistantModelUnavailableError
        assistant_text = assistant_text[:MAX_ASSISTANT_CHARACTERS]

        started_at = time.monotonic()
        wav_data, sample_rate_hz = await self._synthesize(assistant_text)
        sample_format: SampleFormat = "pcm_s16le"
        if reply_format == "ima-adpcm":
            wav_data = await self._encode_ima_adpcm(wav_data)
            sample_rate_hz = adpcm.SAMPLE_RATE_HZ
            sample_format = "ima_adpcm"
        synthesis_ms = int((time.monotonic() - started_at) * 1000)
        turn_id = uuid4()

        self._save_session(
            session_id=session_id,
            device_id=device_id,
            history=history,
            transcript=transcript,
            assistant_text=assistant_text,
        )
        self._save_audio(
            turn_id=turn_id,
            device_id=device_id,
            audio=wav_data,
            sample_rate_hz=sample_rate_hz,
            sample_format=sample_format,
        )
        logger.info(
            "assistant turn complete input_bytes=%d transcription_ms=%d "
            "generation_ms=%d synthesis_ms=%d",
            len(audio),
            transcription_ms,
            generation_ms,
            synthesis_ms,
        )

        return {
            "processing_status": "completed",
            "session_id": session_id,
            "turn_id": turn_id,
            "recognized_text": transcript,
            "assistant_text": assistant_text,
            "audio": {
                "url": f"/api/v1/assistant/turns/{turn_id}/audio",
                "content_type": "audio/wav",
                "sample_rate_hz": sample_rate_hz,
                "channels": 1,
                "sample_format": sample_format,
            },
        }

    def get_audio(self, *, turn_id: UUID, device_id: str) -> CachedAudio | None:
        self._prune_expired()
        key = str(turn_id)
        cached = self._audio.get(key)
        if cached is None or cached.device_id != device_id:
            return None
        self._audio.move_to_end(key)
        return CachedAudio(
            data=cached.data,
            sample_rate_hz=cached.sample_rate_hz,
            sample_format=cached.sample_format,
        )

    async def _transcribe(self, audio: bytes) -> str:
        if (
            not Path(self.settings.whisper_model_path).is_file()
            or shutil.which(self.settings.whisper_binary) is None
        ):
            raise AssistantModelUnavailableError

        with tempfile.NamedTemporaryFile(suffix=".wav", delete=False) as temporary:
            audio_path = Path(temporary.name)

        try:
            with wave.open(str(audio_path), "wb") as wav_file:
                wav_file.setnchannels(1)
                wav_file.setsampwidth(2)
                wav_file.setframerate(16000)
                wav_file.writeframes(audio)

            try:
                process = await asyncio.create_subprocess_exec(
                    self.settings.whisper_binary,
                    "-m",
                    self.settings.whisper_model_path,
                    "-f",
                    str(audio_path),
                    "-t",
                    str(self.settings.whisper_threads),
                    "-l",
                    "en",
                    "-nt",
                    "-np",
                    stdout=asyncio.subprocess.PIPE,
                    stderr=asyncio.subprocess.PIPE,
                )
            except FileNotFoundError as error:
                raise AssistantModelUnavailableError from error

            communication = asyncio.create_task(process.communicate())
            try:
                stdout, _ = await asyncio.wait_for(
                    asyncio.shield(communication),
                    timeout=self.settings.whisper_timeout_seconds,
                )
            except TimeoutError as error:
                process.kill()
                await communication
                raise AssistantTimeoutError from error
            except asyncio.CancelledError:
                process.kill()
                await communication
                raise

            if process.returncode != 0:
                logger.warning(
                    "speech recognition process failed returncode=%s",
                    process.returncode,
                )
                raise AssistantModelUnavailableError
            return stdout.decode("utf-8", errors="replace").strip()
        finally:
            audio_path.unlink(missing_ok=True)

    async def _generate_response(
        self,
        history: list[dict[str, str]],
        transcript: str,
    ) -> str:
        if not self.settings.llm_base_url:
            raise AssistantModelUnavailableError

        messages = [
            {"role": "system", "content": SYSTEM_PROMPT},
            *self._bounded_history(history),
            {"role": "user", "content": transcript},
        ]
        timeout = httpx.Timeout(
            self.settings.llm_timeout_seconds,
            connect=min(3.0, self.settings.llm_timeout_seconds),
        )
        try:
            async with httpx.AsyncClient(timeout=timeout) as client:
                response = await client.post(
                    f"{self.settings.llm_base_url.rstrip('/')}/v1/chat/completions",
                    json={
                        "messages": messages,
                        "max_tokens": 64,
                        "temperature": 0.2,
                        "stream": False,
                    },
                )
        except httpx.TimeoutException as error:
            raise AssistantTimeoutError from error
        except httpx.RequestError as error:
            raise AssistantModelUnavailableError from error

        if response.status_code != 200:
            logger.warning(
                "conversation model returned status=%d",
                response.status_code,
            )
            raise AssistantModelUnavailableError
        try:
            assistant_text = response.json()["choices"][0]["message"]["content"]
        except (ValueError, KeyError, IndexError, TypeError) as error:
            raise AssistantModelUnavailableError from error
        if not isinstance(assistant_text, str):
            raise AssistantModelUnavailableError
        return assistant_text.strip()

    async def _synthesize(self, text: str) -> tuple[bytes, int]:
        model_path = Path(self.settings.piper_model_path)
        config_path = Path(f"{model_path}.json")
        if not model_path.is_file() or not config_path.is_file():
            raise AssistantModelUnavailableError

        try:
            wav_data = await asyncio.wait_for(
                asyncio.to_thread(_synthesize_wav, model_path, config_path, text),
                timeout=self.settings.piper_timeout_seconds,
            )
        except TimeoutError as error:
            raise AssistantTimeoutError from error
        except Exception as error:
            logger.warning("speech synthesis failed error=%s", type(error).__name__)
            raise AssistantModelUnavailableError from error

        if len(wav_data) > MAX_AUDIO_CACHE_BYTES:
            raise AssistantModelUnavailableError
        try:
            with wave.open(io.BytesIO(wav_data), "rb") as wav_file:
                if (
                    wav_file.getnchannels() != 1
                    or wav_file.getsampwidth() != 2
                    or wav_file.getcomptype() != "NONE"
                ):
                    raise AssistantModelUnavailableError
                sample_rate_hz = wav_file.getframerate()
        except (wave.Error, EOFError) as error:
            raise AssistantModelUnavailableError from error
        return wav_data, sample_rate_hz

    @staticmethod
    async def _encode_ima_adpcm(wav_data: bytes) -> bytes:
        try:
            return await asyncio.to_thread(_wav_to_ima_adpcm, wav_data)
        except (wave.Error, EOFError, adpcm.AdpcmError) as error:
            logger.warning("reply audio encoding failed error=%s", type(error).__name__)
            raise AssistantModelUnavailableError from error

    def _get_history(
        self,
        device_id: str,
        requested_session_id: UUID | None,
    ) -> tuple[UUID, list[dict[str, str]]]:
        self._prune_expired()
        if requested_session_id is None:
            return uuid4(), []

        key = str(requested_session_id)
        session = self._sessions.get(key)
        if session is None or session.device_id != device_id:
            raise AssistantSessionNotFoundError
        session.last_access = time.monotonic()
        self._sessions.move_to_end(key)
        return requested_session_id, list(session.messages)

    def _save_session(
        self,
        *,
        session_id: UUID,
        device_id: str,
        history: list[dict[str, str]],
        transcript: str,
        assistant_text: str,
    ) -> None:
        messages = [
            *history,
            {"role": "user", "content": transcript},
            {"role": "assistant", "content": assistant_text},
        ][-MAX_SESSION_MESSAGES:]
        key = str(session_id)
        self._sessions[key] = _Session(
            device_id=device_id,
            messages=messages,
            last_access=time.monotonic(),
        )
        self._sessions.move_to_end(key)
        while len(self._sessions) > MAX_SESSION_COUNT:
            self._sessions.popitem(last=False)

    def _save_audio(
        self,
        *,
        turn_id: UUID,
        device_id: str,
        audio: bytes,
        sample_rate_hz: int,
        sample_format: SampleFormat = "pcm_s16le",
    ) -> None:
        self._prune_expired()
        key = str(turn_id)
        self._audio[key] = _CachedAudio(
            device_id=device_id,
            data=audio,
            sample_rate_hz=sample_rate_hz,
            sample_format=sample_format,
            expires_at=time.monotonic() + AUDIO_CACHE_SECONDS,
        )
        self._audio_bytes += len(audio)
        while (
            len(self._audio) > MAX_AUDIO_CACHE_ITEMS
            or self._audio_bytes > MAX_AUDIO_CACHE_BYTES
        ):
            _, expired = self._audio.popitem(last=False)
            self._audio_bytes -= len(expired.data)

    def _prune_expired(self) -> None:
        now = time.monotonic()
        expired_sessions = [
            key
            for key, session in self._sessions.items()
            if now - session.last_access > SESSION_IDLE_SECONDS
        ]
        for key in expired_sessions:
            self._sessions.pop(key, None)

        expired_audio = [
            key
            for key, audio in self._audio.items()
            if now >= audio.expires_at
        ]
        for key in expired_audio:
            expired = self._audio.pop(key)
            self._audio_bytes -= len(expired.data)

    @staticmethod
    def _bounded_history(history: list[dict[str, str]]) -> list[dict[str, str]]:
        bounded = [
            {"role": message["role"], "content": message["content"][:1000]}
            for message in history[-MAX_SESSION_MESSAGES:]
        ]
        while (
            bounded
            and sum(len(message["content"]) for message in bounded)
            > MAX_SESSION_HISTORY_CHARACTERS
        ):
            bounded.pop(0)
        return bounded
