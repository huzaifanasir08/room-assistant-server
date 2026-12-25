import asyncio
from collections.abc import Iterator
from datetime import UTC, datetime
from typing import Any

import httpx
import pytest

from app.config import get_settings
from app.main import app
from app.services.device_state import DeviceReport, DeviceStateStore, get_device_state

DEVICE_ID = "room-esp32-01"
DEVICE_TOKEN = "test-token-with-sufficient-length-123456"


class FakeClock:
    def __init__(self) -> None:
        self.now = 1000.0

    def __call__(self) -> float:
        return self.now


@pytest.fixture
def clock() -> FakeClock:
    return FakeClock()


@pytest.fixture
def store(clock: FakeClock) -> DeviceStateStore:
    return DeviceStateStore(clock=clock, wall_clock=lambda: datetime(2026, 12, 26, tzinfo=UTC))


@pytest.fixture(autouse=True)
def configured(monkeypatch: pytest.MonkeyPatch, store: DeviceStateStore) -> Iterator[None]:
    monkeypatch.setenv("ROOM_ASSISTANT_DEVICE_ID", DEVICE_ID)
    monkeypatch.setenv("ROOM_ASSISTANT_DEVICE_TOKEN", DEVICE_TOKEN)
    get_settings.cache_clear()
    app.dependency_overrides[get_device_state] = lambda: store
    yield
    app.dependency_overrides.clear()
    get_settings.cache_clear()


def sync_body(**overrides: Any) -> dict[str, Any]:
    body = {
        "device_id": DEVICE_ID,
        "firmware_version": "0.12.0",
        "uptime_seconds": 120,
        "wifi_rssi": -58,
        "relays": {"wall": False, "roof": True, "fan": False, "socket": False},
        "volume": 50,
        "awake": False,
        "applied_command_id": 0,
    }
    body.update(overrides)
    return body


def post_sync(body: dict[str, Any], token: str | None = DEVICE_TOKEN) -> httpx.Response:
    async def send() -> httpx.Response:
        transport = httpx.ASGITransport(app=app)
        async with httpx.AsyncClient(transport=transport, base_url="http://testserver") as client:
            headers = {"Authorization": f"Bearer {token}"} if token else {}
            return await client.post("/api/v1/devices/sync", json=body, headers=headers)

    return asyncio.run(send())


def test_sync_requires_the_device_token() -> None:
    assert post_sync(sync_body(), token=None).status_code == 401
    assert post_sync(sync_body(), token="wrong-token-wrong-token-wrong-token").status_code == 401


def test_sync_stores_the_report(store: DeviceStateStore) -> None:
    response = post_sync(sync_body())
    assert response.status_code == 200
    assert response.json()["commands"] == []
    status = asyncio.run(store.status())
    assert status.online
    assert status.report is not None
    assert status.report.relays == {"wall": False, "roof": True, "fan": False, "socket": False}
    assert status.report.wifi_rssi == -58


def test_sync_rejects_bad_reports() -> None:
    assert post_sync(sync_body(volume=101)).status_code == 422
    assert post_sync(sync_body(relays={"wall": True})).status_code == 422
    assert post_sync(sync_body(applied_command_id=-1)).status_code == 422


def test_queued_commands_are_returned_until_acknowledged(store: DeviceStateStore) -> None:
    [fan] = asyncio.run(store.enqueue_relays(["fan"], True))
    volume = asyncio.run(store.enqueue_volume(30))

    commands = post_sync(sync_body()).json()["commands"]
    assert commands == [
        {"id": fan.id, "kind": "relay", "relay": "fan", "on": True, "value": None},
        {"id": volume.id, "kind": "volume", "relay": None, "on": None, "value": 30},
    ]
    # Not acknowledged yet: sent again.
    assert len(post_sync(sync_body()).json()["commands"]) == 2
    # The board carried out the fan only.
    assert post_sync(sync_body(applied_command_id=fan.id)).json()["commands"][0]["kind"] == "volume"
    assert post_sync(sync_body(applied_command_id=volume.id)).json()["commands"] == []


def test_an_acknowledgement_from_before_a_restart_drops_nothing(store: DeviceStateStore) -> None:
    [fan] = asyncio.run(store.enqueue_relays(["fan"], True))
    commands = post_sync(sync_body(applied_command_id=fan.id + 10_000)).json()["commands"]
    assert [c["id"] for c in commands] == [fan.id]


def test_a_newer_command_replaces_a_waiting_one(store: DeviceStateStore) -> None:
    asyncio.run(store.enqueue_relays(["fan"], True))
    asyncio.run(store.enqueue_relays(["fan"], False))
    commands = post_sync(sync_body()).json()["commands"]
    assert [(c["relay"], c["on"]) for c in commands] == [("fan", False)]


def test_the_queue_holds_one_command_per_relay_and_volume(store: DeviceStateStore) -> None:
    for value in range(30):
        asyncio.run(store.enqueue_relays(["wall", "roof", "fan", "socket"], value % 2 == 0))
        asyncio.run(store.enqueue_volume(value))
    commands = post_sync(sync_body()).json()["commands"]
    assert len(commands) == 5
    assert {c["relay"] for c in commands if c["kind"] == "relay"} == {"wall", "roof", "fan", "socket"}
    assert [c["value"] for c in commands if c["kind"] == "volume"] == [29]
    assert all(c["on"] is False for c in commands if c["kind"] == "relay")


def test_online_only_within_eight_seconds(store: DeviceStateStore, clock: FakeClock) -> None:
    assert not asyncio.run(store.status()).online
    post_sync(sync_body())
    clock.now += 8
    assert asyncio.run(store.status()).online
    clock.now += 0.5
    status = asyncio.run(store.status())
    assert not status.online
    assert status.seconds_since_seen == pytest.approx(8.5)


def test_report_dataclass_is_what_the_route_builds(store: DeviceStateStore) -> None:
    post_sync(sync_body(awake=True, volume=70))
    report = asyncio.run(store.status()).report
    assert report == DeviceReport(
        firmware_version="0.12.0",
        uptime_seconds=120,
        wifi_rssi=-58,
        relays={"wall": False, "roof": True, "fan": False, "socket": False},
        volume=70,
        awake=True,
    )


def test_successful_syncs_are_left_out_of_the_access_log() -> None:
    import logging

    from app.core.logging import QuietSyncFilter

    def record(path: str, status: int) -> logging.LogRecord:
        return logging.LogRecord(
            "uvicorn.access", logging.INFO, __file__, 1, '%s - "%s %s HTTP/%s" %d',
            ("1.2.3.4:5", "POST", path, "1.1", status), None,
        )

    quiet = QuietSyncFilter()
    assert not quiet.filter(record("/api/v1/devices/sync", 200))
    assert quiet.filter(record("/api/v1/devices/sync", 401))
    assert quiet.filter(record("/api/v1/devices/heartbeat", 200))
