import asyncio
from collections.abc import Iterator
from datetime import UTC, datetime
from typing import Any

import httpx
import pytest

from app.config import get_settings
from app.main import app

DEVICE_ID = "room-esp32-01"
DEVICE_TOKEN = "test-token-with-sufficient-length-123456"


@pytest.fixture(autouse=True)
def configured_device(monkeypatch: pytest.MonkeyPatch) -> Iterator[None]:
    monkeypatch.setenv("ROOM_ASSISTANT_DEVICE_ID", DEVICE_ID)
    monkeypatch.setenv("ROOM_ASSISTANT_DEVICE_TOKEN", DEVICE_TOKEN)
    get_settings.cache_clear()
    yield
    get_settings.cache_clear()


def post_json(
    path: str,
    body: dict[str, Any],
    token: str | None = DEVICE_TOKEN,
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
            return await client.post(path, json=body, headers=headers)

    return asyncio.run(send())


def post_audio(
    body: bytes,
    *,
    token: str | None = DEVICE_TOKEN,
    device_id: str | None = DEVICE_ID,
    content_type: str = "application/octet-stream",
) -> httpx.Response:
    async def send() -> httpx.Response:
        transport = httpx.ASGITransport(app=app)
        async with httpx.AsyncClient(
            transport=transport,
            base_url="http://testserver",
        ) as client:
            headers = {"Content-Type": content_type}
            if token is not None:
                headers["Authorization"] = f"Bearer {token}"
            if device_id is not None:
                headers["X-Device-ID"] = device_id
            return await client.post(
                "/api/v1/audio/chunk",
                content=body,
                headers=headers,
            )

    return asyncio.run(send())


def test_valid_audio_chunk_is_accepted() -> None:
    audio = b"\x01\x00\x02\x00"

    response = post_audio(audio)

    assert response.status_code == 200
    assert response.json() == {
        "status": "ok",
        "message": "Audio chunk received",
        "device_id": DEVICE_ID,
        "bytes_received": len(audio),
    }


def test_audio_chunk_with_invalid_authentication_is_rejected() -> None:
    response = post_audio(b"\x01\x00", token="invalid-token")

    assert response.status_code == 401


def test_audio_chunk_with_unknown_device_is_rejected() -> None:
    response = post_audio(b"\x01\x00", device_id="unregistered-esp32")

    assert response.status_code == 401


def test_empty_audio_chunk_is_rejected() -> None:
    response = post_audio(b"")

    assert response.status_code == 400


def test_audio_chunk_with_invalid_content_type_is_rejected() -> None:
    response = post_audio(b"\x01\x00", content_type="application/json")

    assert response.status_code == 415


def test_oversized_audio_chunk_is_rejected() -> None:
    response = post_audio(bytes(64 * 1024 + 1))

    assert response.status_code == 413


def test_audio_chunk_with_incomplete_pcm_sample_is_rejected() -> None:
    response = post_audio(b"\x01")

    assert response.status_code == 400


def test_valid_heartbeat_returns_utc_server_time() -> None:
    response = post_json(
        "/api/v1/devices/heartbeat",
        {
            "device_id": DEVICE_ID,
            "firmware_version": "0.1.0",
            "uptime_seconds": 120,
            "wifi_rssi": -55,
        },
    )

    assert response.status_code == 200
    data = response.json()
    assert data["status"] == "ok"
    assert data["message"] == "Heartbeat received"
    assert data["device_id"] == DEVICE_ID
    server_time = datetime.fromisoformat(data["server_time"].replace("Z", "+00:00"))
    assert server_time.tzinfo == UTC
    assert abs((datetime.now(UTC) - server_time).total_seconds()) < 5


def test_valid_test_message_returns_reply() -> None:
    response = post_json(
        "/api/v1/devices/test-message",
        {"device_id": DEVICE_ID, "message": "Hello from ESP32"},
    )

    assert response.status_code == 200
    assert response.json() == {
        "status": "ok",
        "device_id": DEVICE_ID,
        "received_message": "Hello from ESP32",
        "reply": "Hello! VPS communication is working.",
    }


def test_missing_authentication_is_rejected() -> None:
    response = post_json(
        "/api/v1/devices/test-message",
        {"device_id": DEVICE_ID, "message": "Hello from ESP32"},
        token=None,
    )

    assert response.status_code == 401
    assert response.headers["www-authenticate"] == "Bearer"


def test_invalid_authentication_is_rejected() -> None:
    response = post_json(
        "/api/v1/devices/test-message",
        {"device_id": DEVICE_ID, "message": "Hello from ESP32"},
        token="invalid-token",
    )

    assert response.status_code == 401


def test_unknown_device_is_rejected() -> None:
    response = post_json(
        "/api/v1/devices/test-message",
        {"device_id": "unregistered-esp32", "message": "Hello from ESP32"},
    )

    assert response.status_code == 401


def test_invalid_heartbeat_data_is_rejected() -> None:
    response = post_json(
        "/api/v1/devices/heartbeat",
        {
            "device_id": DEVICE_ID,
            "firmware_version": "0.1.0",
            "uptime_seconds": -1,
            "wifi_rssi": -55,
        },
    )

    assert response.status_code == 422


def test_missing_device_configuration_disables_authenticated_endpoints(
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    monkeypatch.setenv("ROOM_ASSISTANT_DEVICE_TOKEN", "")
    get_settings.cache_clear()

    response = post_json(
        "/api/v1/devices/test-message",
        {"device_id": DEVICE_ID, "message": "Hello from ESP32"},
    )

    assert response.status_code == 503
