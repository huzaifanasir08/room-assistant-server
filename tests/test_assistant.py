import asyncio
import io
import json
import struct
import sys
import types
import wave
from collections.abc import Iterator
from typing import Any
from uuid import UUID

import httpx
import pytest

from app.config import get_settings
from app.core import adpcm
from app.main import app
from app.services import assistant as assistant_module
from app.services.assistant import (
    AssistantBusyError,
    AssistantModelUnavailableError,
    AssistantNoSpeechError,
    AssistantService,
    AssistantSupersededError,
    AssistantTimeoutError,
)
from app.api.routes.assistant import get_assistant_service

DEVICE_ID = "room-esp32-01"
DEVICE_TOKEN = "test-token-with-sufficient-length-123456"
AUDIO = b"\x01\x00\x02\x00"


@pytest.fixture(autouse=True)
def configured_device(monkeypatch: pytest.MonkeyPatch) -> Iterator[None]:
    monkeypatch.setenv("ROOM_ASSISTANT_DEVICE_ID", DEVICE_ID)
    monkeypatch.setenv("ROOM_ASSISTANT_DEVICE_TOKEN", DEVICE_TOKEN)
    get_settings.cache_clear()
    yield
    app.dependency_overrides.pop(get_assistant_service, None)
    get_settings.cache_clear()


@pytest.fixture
def mocked_assistant(monkeypatch: pytest.MonkeyPatch) -> AssistantService:
    service = AssistantService(get_settings())

    async def transcribe(_: bytes) -> str:
        return "Hello, assistant."

    async def generate_response(
        _: list[dict[str, str]],
        transcript: str,
    ) -> str:
        return f"Reply to: {transcript}"

    async def synthesize(_: str) -> tuple[bytes, int]:
        output = io.BytesIO()
        with wave.open(output, "wb") as wav_file:
            wav_file.setnchannels(1)
            wav_file.setsampwidth(2)
            wav_file.setframerate(22050)
            wav_file.writeframes(b"\x00\x00" * 2205)
        return output.getvalue(), 22050

    monkeypatch.setattr(service, "_transcribe", transcribe)
    monkeypatch.setattr(service, "_generate_response", generate_response)
    monkeypatch.setattr(service, "_synthesize", synthesize)
    monkeypatch.setitem(
        app.dependency_overrides,
        get_assistant_service,
        lambda: service,
    )
    return service


def post_turn(
    body: bytes = AUDIO,
    *,
    token: str | None = DEVICE_TOKEN,
    device_id: str | None = DEVICE_ID,
    content_type: str = "application/octet-stream",
    session_id: str | None = None,
    wake_word: str | None = None,
    reply_audio: str | None = None,
) -> httpx.Response:
    async def send() -> httpx.Response:
        transport = httpx.ASGITransport(app=app)
        async with httpx.AsyncClient(
            transport=transport,
            base_url="http://testserver",
        ) as client:
            headers: dict[str, str] = {"Content-Type": content_type}
            if wake_word is not None:
                headers["X-Wake-Word"] = wake_word
            if reply_audio is not None:
                headers["X-Reply-Audio"] = reply_audio
            if token is not None:
                headers["Authorization"] = f"Bearer {token}"
            if device_id is not None:
                headers["X-Device-ID"] = device_id
            if session_id is not None:
                headers["X-Session-ID"] = session_id
            return await client.post(
                "/api/v1/assistant/turn",
                content=body,
                headers=headers,
            )

    return asyncio.run(send())


def get_audio(
    turn_id: str,
    *,
    token: str | None = DEVICE_TOKEN,
    device_id: str | None = DEVICE_ID,
) -> httpx.Response:
    async def send() -> httpx.Response:
        transport = httpx.ASGITransport(app=app)
        async with httpx.AsyncClient(
            transport=transport,
            base_url="http://testserver",
        ) as client:
            headers = {}
            if token is not None:
                headers["Authorization"] = f"Bearer {token}"
            if device_id is not None:
                headers["X-Device-ID"] = device_id
            return await client.get(
                f"/api/v1/assistant/turns/{turn_id}/audio",
                headers=headers,
            )

    return asyncio.run(send())


def test_assistant_turn_returns_text_and_audio_reference(
    mocked_assistant: AssistantService,
) -> None:
    response = post_turn()

    assert response.status_code == 200
    data = response.json()
    assert data["processing_status"] == "completed"
    assert UUID(data["session_id"])
    assert UUID(data["turn_id"])
    assert data["recognized_text"] == "Hello, assistant."
    assert data["assistant_text"] == "Reply to: Hello, assistant."
    assert data["audio"] == {
        "url": f"/api/v1/assistant/turns/{data['turn_id']}/audio",
        "content_type": "audio/wav",
        "sample_rate_hz": 22050,
        "channels": 1,
        "sample_format": "pcm_s16le",
    }

    audio_response = get_audio(data["turn_id"])
    assert audio_response.status_code == 200
    assert audio_response.headers["content-type"] == "audio/wav"
    assert audio_response.headers["cache-control"] == "no-store"
    assert audio_response.headers["x-audio-sample-rate"] == "22050"
    assert audio_response.content.startswith(b"RIFF")


def test_model_response_is_capped_for_voice_latency(
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    service = AssistantService(get_settings())
    request_payload: dict[str, Any] = {}

    async def handle_request(request: httpx.Request) -> httpx.Response:
        request_payload.update(json.loads(request.content))
        return httpx.Response(
            200,
            json={"choices": [{"message": {"content": "A concise answer."}}]},
        )

    client_type = httpx.AsyncClient
    transport = httpx.MockTransport(handle_request)
    monkeypatch.setattr(
        "app.services.assistant.httpx.AsyncClient",
        lambda **kwargs: client_type(transport=transport, **kwargs),
    )

    answer = asyncio.run(
        service._generate_response([], "A short question?")
    )

    assert answer == "A concise answer."
    assert request_payload["max_tokens"] == 64


def test_assistant_turn_continues_device_bound_session(
    monkeypatch: pytest.MonkeyPatch,
    mocked_assistant: AssistantService,
) -> None:
    generated: list[tuple[list[dict[str, str]], str]] = []

    async def generate_response(
        history: list[dict[str, str]],
        transcript: str,
    ) -> str:
        generated.append((history, transcript))
        return "A response."

    monkeypatch.setattr(mocked_assistant, "_generate_response", generate_response)
    first = post_turn()
    session_id = first.json()["session_id"]

    async def transcribe_second(_: bytes) -> str:
        return "Continue please."

    monkeypatch.setattr(mocked_assistant, "_transcribe", transcribe_second)
    second = post_turn(session_id=session_id)

    assert second.status_code == 200
    assert second.json()["session_id"] == session_id
    assert generated[1] == (
        [
            {"role": "user", "content": "Hello, assistant."},
            {"role": "assistant", "content": "A response."},
        ],
        "Continue please.",
    )


@pytest.mark.parametrize(
    ("body", "content_type", "expected_status"),
    [
        (b"", "application/octet-stream", 400),
        (b"\x01", "application/octet-stream", 400),
        (AUDIO, "application/json", 415),
        (bytes(960_001), "application/octet-stream", 413),
    ],
)
def test_invalid_audio_requests_are_rejected(
    mocked_assistant: AssistantService,
    body: bytes,
    content_type: str,
    expected_status: int,
) -> None:
    response = post_turn(body, content_type=content_type)

    assert response.status_code == expected_status


def test_invalid_authentication_is_rejected(
    mocked_assistant: AssistantService,
) -> None:
    assert post_turn(token="invalid-token").status_code == 401
    assert post_turn(device_id="unregistered-esp32").status_code == 401


def test_missing_or_malformed_session_is_rejected(
    mocked_assistant: AssistantService,
) -> None:
    unknown_session = post_turn(session_id=str(UUID(int=1)))
    malformed_session = post_turn(session_id="not-a-uuid")

    assert unknown_session.status_code == 404
    assert malformed_session.status_code == 422


@pytest.mark.parametrize(
    ("failure", "expected_status"),
    [
        (AssistantModelUnavailableError, 503),
        (AssistantTimeoutError, 504),
        (AssistantNoSpeechError, 422),
        (AssistantSupersededError, 409),
    ],
)
def test_model_failures_have_safe_http_responses(
    monkeypatch: pytest.MonkeyPatch,
    mocked_assistant: AssistantService,
    failure: type[Exception],
    expected_status: int,
) -> None:
    async def fail(_: bytes) -> str:
        raise failure

    monkeypatch.setattr(mocked_assistant, "_transcribe", fail)

    response = post_turn()

    assert response.status_code == expected_status


def test_newer_turn_from_same_device_supersedes_running_turn(
    monkeypatch: pytest.MonkeyPatch,
    mocked_assistant: AssistantService,
) -> None:
    async def scenario() -> dict[str, Any]:
        first_started = asyncio.Event()
        calls = 0

        async def transcribe(_: bytes) -> str:
            nonlocal calls
            calls += 1
            if calls == 1:
                first_started.set()
                await asyncio.Event().wait()  # runs until cancelled
            return "Second question."

        monkeypatch.setattr(mocked_assistant, "_transcribe", transcribe)
        first = asyncio.create_task(
            mocked_assistant.process_turn(
                device_id=DEVICE_ID, audio=AUDIO, requested_session_id=None
            )
        )
        await first_started.wait()
        second = await mocked_assistant.process_turn(
            device_id=DEVICE_ID, audio=AUDIO, requested_session_id=None
        )
        with pytest.raises(AssistantSupersededError):
            await first
        return second

    result = asyncio.run(scenario())

    assert result["recognized_text"] == "Second question."


def test_other_device_is_busy_while_a_turn_runs(
    monkeypatch: pytest.MonkeyPatch,
    mocked_assistant: AssistantService,
) -> None:
    async def scenario() -> None:
        started = asyncio.Event()

        async def transcribe(_: bytes) -> str:
            started.set()
            await asyncio.Event().wait()
            return ""

        monkeypatch.setattr(mocked_assistant, "_transcribe", transcribe)
        first = asyncio.create_task(
            mocked_assistant.process_turn(
                device_id=DEVICE_ID, audio=AUDIO, requested_session_id=None
            )
        )
        await started.wait()
        with pytest.raises(AssistantBusyError):
            await mocked_assistant.process_turn(
                device_id="other-device", audio=AUDIO, requested_session_id=None
            )
        first.cancel()
        with pytest.raises(asyncio.CancelledError):
            await first

    asyncio.run(scenario())


def test_speech_voice_is_loaded_once_and_reused(
    tmp_path: Any,
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    model = tmp_path / "voice.onnx"
    model.write_bytes(b"model")
    (tmp_path / "voice.onnx.json").write_text("{}")
    loads: list[Any] = []

    class FakeVoice:
        @classmethod
        def load(cls, model_path: Any, config_path: Any = None) -> "FakeVoice":
            loads.append(model_path)
            return cls()

        def synthesize_wav(self, _: str, wav_file: wave.Wave_write) -> None:
            wav_file.setnchannels(1)
            wav_file.setsampwidth(2)
            wav_file.setframerate(22050)
            wav_file.writeframes(b"\x00\x00" * 100)

    monkeypatch.setitem(sys.modules, "piper_tts", types.SimpleNamespace(PiperVoice=FakeVoice))
    monkeypatch.setattr(assistant_module, "_voices", {})
    settings = get_settings().model_copy(update={"piper_model_path": str(model)})
    service = AssistantService(settings)

    for _ in range(2):
        wav_data, sample_rate_hz = asyncio.run(service._synthesize("Hello."))
        assert sample_rate_hz == 22050
        assert wav_data.startswith(b"RIFF")

    assert len(loads) == 1


def use_transcript(
    monkeypatch: pytest.MonkeyPatch, service: AssistantService, text: str
) -> list[str]:
    """Makes the mocked service hear `text`; returns the prompts sent to the model."""
    prompts: list[str] = []

    async def transcribe(_: bytes) -> str:
        return text

    async def generate_response(_: list[dict[str, str]], transcript: str) -> str:
        prompts.append(transcript)
        return f"Reply to: {transcript}"

    monkeypatch.setattr(service, "_transcribe", transcribe)
    monkeypatch.setattr(service, "_generate_response", generate_response)
    return prompts


@pytest.mark.parametrize(
    ("text", "question"),
    [
        ("Alexa, what is the capital of France?", "what is the capital of France?"),
        ("Okay, Alexa what time is it", "what time is it"),
        ("Hey Neura, tell me a joke.", "tell me a joke."),
        ("Hi Nora. Turn on the light.", "Turn on the light."),
    ],
)
def test_wake_phrase_is_stripped_before_the_model_sees_it(
    monkeypatch: pytest.MonkeyPatch,
    mocked_assistant: AssistantService,
    text: str,
    question: str,
) -> None:
    prompts = use_transcript(monkeypatch, mocked_assistant, text)

    response = post_turn(wake_word="required")

    assert response.status_code == 200
    data = response.json()
    assert data["processing_status"] == "completed"
    assert data["recognized_text"] == question
    assert prompts == [question]


@pytest.mark.parametrize(
    "text",
    ["What is the capital of France?", "Tell me more about the Alexa devices you know."],
)
def test_sleeping_device_gets_no_reply_without_the_wake_phrase(
    monkeypatch: pytest.MonkeyPatch,
    mocked_assistant: AssistantService,
    text: str,
) -> None:
    prompts = use_transcript(monkeypatch, mocked_assistant, text)

    response = post_turn(wake_word="required")

    assert response.status_code == 200
    data = response.json()
    assert data["processing_status"] == "no_wake_word"
    assert data["recognized_text"] == text
    assert data["assistant_text"] is None
    assert data["audio"] is None
    assert prompts == []


@pytest.mark.parametrize("mode", ["required", "optional"])
def test_wake_phrase_alone_generates_no_reply(
    monkeypatch: pytest.MonkeyPatch,
    mocked_assistant: AssistantService,
    mode: str,
) -> None:
    prompts = use_transcript(monkeypatch, mocked_assistant, "Alexa.")

    response = post_turn(wake_word=mode)

    assert response.status_code == 200
    assert response.json()["processing_status"] == "wake_word_only"
    assert prompts == []


def test_awake_device_is_answered_without_the_wake_phrase(
    monkeypatch: pytest.MonkeyPatch,
    mocked_assistant: AssistantService,
) -> None:
    prompts = use_transcript(monkeypatch, mocked_assistant, "And what about Spain?")

    response = post_turn(wake_word="optional")

    assert response.status_code == 200
    assert response.json()["processing_status"] == "completed"
    assert prompts == ["And what about Spain?"]


def test_no_wake_word_header_keeps_the_transcript_unchanged(
    monkeypatch: pytest.MonkeyPatch,
    mocked_assistant: AssistantService,
) -> None:
    prompts = use_transcript(monkeypatch, mocked_assistant, "Alexa.")

    response = post_turn()

    assert response.status_code == 200
    assert response.json()["processing_status"] == "completed"
    assert prompts == ["Alexa."]


def test_invalid_wake_word_header_is_rejected(
    mocked_assistant: AssistantService,
) -> None:
    assert post_turn(wake_word="sometimes").status_code == 422


def test_adpcm_turn_is_decoded_before_transcription(
    monkeypatch: pytest.MonkeyPatch,
    mocked_assistant: AssistantService,
) -> None:
    pcm = bytes(range(256)) * 40  # 5120 bytes, 2560 samples
    heard: list[int] = []

    async def transcribe(audio: bytes) -> str:
        heard.append(len(audio))
        return "Hello."

    monkeypatch.setattr(mocked_assistant, "_transcribe", transcribe)

    response = post_turn(adpcm.encode_blocks(pcm), content_type="audio/x-ima-adpcm")

    assert response.status_code == 200
    assert heard and abs(heard[0] - len(pcm)) <= 2


@pytest.mark.parametrize(
    ("body", "status_code"),
    [
        (b"", 400),
        (b"\x00\x00\x63\x00" + bytes(252), 400),  # step index 99
        (bytes(4) * 70_000, 413),
    ],
)
def test_invalid_adpcm_turns_are_rejected(
    mocked_assistant: AssistantService,
    body: bytes,
    status_code: int,
) -> None:
    assert post_turn(body, content_type="audio/x-ima-adpcm").status_code == status_code


def test_adpcm_reply_audio_is_16_khz_ima_adpcm_wav(
    mocked_assistant: AssistantService,
) -> None:
    response = post_turn(reply_audio="ima-adpcm")

    assert response.status_code == 200
    reference = response.json()["audio"]
    assert reference["sample_format"] == "ima_adpcm"
    assert reference["sample_rate_hz"] == 16000

    audio = get_audio(response.json()["turn_id"])
    assert audio.status_code == 200
    assert audio.headers["X-Audio-Sample-Format"] == "ima_adpcm"
    wav = audio.content
    assert wav[:4] == b"RIFF" and wav[8:12] == b"WAVE"
    fmt_tag, channels, rate = struct.unpack_from("<HHI", wav, 20)
    assert (fmt_tag, channels, rate) == (0x11, 1, 16000)
    data_at = wav.index(b"data") + 8
    samples = len(adpcm.decode_blocks(wav[data_at:])) // 2
    assert abs(samples - 1600) <= 2  # 0.1 s of the mocked 22.05 kHz reply


def test_default_reply_audio_stays_pcm_wav(mocked_assistant: AssistantService) -> None:
    response = post_turn()

    assert response.json()["audio"]["sample_format"] == "pcm_s16le"
    audio = get_audio(response.json()["turn_id"])
    with wave.open(io.BytesIO(audio.content), "rb") as wav_file:
        assert wav_file.getframerate() == 22050


def test_invalid_reply_audio_header_is_rejected(
    mocked_assistant: AssistantService,
) -> None:
    assert post_turn(reply_audio="mp3").status_code == 422
