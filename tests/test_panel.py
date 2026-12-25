import asyncio
import time
from collections.abc import Iterator
from datetime import UTC, datetime
from typing import Any

import httpx
import pytest

from app.config import get_settings
from app.core import panel_auth
from app.core.panel_auth import LoginLimiter, get_login_limiter
from app.main import app
from app.services.device_state import DeviceStateStore, get_device_state

PASSWORD = "correct horse battery"
PASSWORD_HASH = panel_auth.hash_password(PASSWORD)
SECRET = "s" * 64
PANEL = {"X-Panel-Request": "1"}


@pytest.fixture
def store() -> DeviceStateStore:
    return DeviceStateStore(wall_clock=lambda: datetime(2026, 12, 26, tzinfo=UTC))


@pytest.fixture
def limiter() -> LoginLimiter:
    return LoginLimiter()


@pytest.fixture(autouse=True)
def overrides(store: DeviceStateStore, limiter: LoginLimiter) -> Iterator[None]:
    app.dependency_overrides[get_device_state] = lambda: store
    app.dependency_overrides[get_login_limiter] = lambda: limiter
    yield
    app.dependency_overrides.clear()
    get_settings.cache_clear()


@pytest.fixture
def configured(monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.setenv("ROOM_ASSISTANT_PANEL_PASSWORD_HASH", PASSWORD_HASH)
    monkeypatch.setenv("ROOM_ASSISTANT_PANEL_SESSION_SECRET", SECRET)
    get_settings.cache_clear()


def call(*requests: tuple[str, str, dict[str, Any]]) -> list[httpx.Response]:
    """Sends the requests in order with one client, so a login cookie carries over."""

    async def send() -> list[httpx.Response]:
        transport = httpx.ASGITransport(app=app)
        async with httpx.AsyncClient(transport=transport, base_url="https://testserver") as client:
            return [await client.request(method, url, **kwargs) for method, url, kwargs in requests]

    return asyncio.run(send())


def login(password: str = PASSWORD) -> tuple[str, str, dict[str, Any]]:
    return ("POST", "/api/v1/panel/login", {"json": {"password": password}, "headers": PANEL})


def logged_in(*requests: tuple[str, str, dict[str, Any]]) -> list[httpx.Response]:
    first, *rest = call(login(), *requests)
    assert first.status_code == 204
    return rest


def relay(name: str, on: bool, headers: dict[str, str] = PANEL) -> tuple[str, str, dict[str, Any]]:
    return ("POST", "/api/v1/panel/relays", {"json": {"relay": name, "on": on}, "headers": headers})


def volume(value: int) -> tuple[str, str, dict[str, Any]]:
    return ("POST", "/api/v1/panel/volume", {"json": {"value": value}, "headers": PANEL})


STATUS = ("GET", "/api/v1/panel/status", {})


def test_the_page_is_served_with_a_strict_policy() -> None:
    [response] = call(("GET", "/panel", {}))
    assert response.status_code == 200
    assert response.headers["content-type"].startswith("text/html")
    assert "default-src 'none'" in response.headers["content-security-policy"]
    assert "frame-ancestors 'none'" in response.headers["content-security-policy"]
    assert response.headers["x-frame-options"] == "DENY"
    assert response.headers["cache-control"] == "no-store"
    assert "Room Assistant" in response.text


def test_every_route_answers_503_until_the_password_is_set() -> None:
    responses = call(login(), STATUS, relay("fan", True), volume(40))
    assert [r.status_code for r in responses] == [503] * 4
    assert "panel_password.py" in responses[0].json()["detail"]


def test_a_short_session_secret_counts_as_not_set(configured: None, monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.setenv("ROOM_ASSISTANT_PANEL_SESSION_SECRET", "short")
    get_settings.cache_clear()
    assert call(login())[0].status_code == 503


@pytest.mark.usefixtures("configured")
def test_the_right_password_sets_a_strict_cookie() -> None:
    [response] = call(login())
    assert response.status_code == 204
    cookie = response.headers["set-cookie"]
    assert cookie.startswith(f"{panel_auth.SESSION_COOKIE}=")
    lowered = cookie.lower()
    for attribute in ("httponly", "secure", "samesite=strict", "path=/", f"max-age={panel_auth.SESSION_SECONDS}"):
        assert attribute in lowered
    assert PASSWORD not in cookie


@pytest.mark.usefixtures("configured")
def test_a_wrong_password_is_refused() -> None:
    [response] = call(login("not the password"))
    assert response.status_code == 401
    assert "set-cookie" not in response.headers


@pytest.mark.usefixtures("configured")
def test_logins_lock_after_five_wrong_passwords(limiter: LoginLimiter) -> None:
    responses = call(*[login("wrong password") for _ in range(panel_auth.MAX_FAILURES)], login())
    assert [r.status_code for r in responses] == [401] * panel_auth.MAX_FAILURES + [429]
    assert int(responses[-1].headers["retry-after"]) > 0
    # Unlocks once the lockout has passed.
    assert limiter.locked_for(time.monotonic() + panel_auth.LOCKOUT_SECONDS + 1) == 0


@pytest.mark.usefixtures("configured")
def test_a_right_password_clears_earlier_failures(limiter: LoginLimiter) -> None:
    wrong = [login("wrong password") for _ in range(panel_auth.MAX_FAILURES - 1)]
    call(*wrong, login(), *wrong)
    assert limiter.locked_for(time.monotonic()) == 0


@pytest.mark.usefixtures("configured")
def test_changes_need_the_panel_header() -> None:
    assert call(("POST", "/api/v1/panel/login", {"json": {"password": PASSWORD}}))[0].status_code == 403
    [response] = logged_in(relay("fan", True, headers={}))
    assert response.status_code == 403


@pytest.mark.usefixtures("configured")
def test_routes_need_a_session() -> None:
    responses = call(STATUS, relay("fan", True), volume(40))
    assert [r.status_code for r in responses] == [401] * 3


@pytest.mark.usefixtures("configured")
@pytest.mark.parametrize(
    "cookie",
    [
        "garbage",
        panel_auth.make_session(SECRET, time.time()).replace(".", ".0", 1),
        panel_auth.make_session("another secret, another secret, other", time.time()),
        panel_auth.make_session(SECRET, time.time() - panel_auth.SESSION_SECONDS - 1),
    ],
    ids=["garbage", "tampered", "other-secret", "expired"],
)
def test_a_bad_session_is_refused(cookie: str) -> None:
    [response] = call(("GET", "/api/v1/panel/status", {"headers": {"Cookie": f"{panel_auth.SESSION_COOKIE}={cookie}"}}))
    assert response.status_code == 401


@pytest.mark.usefixtures("configured")
def test_logout_clears_the_cookie() -> None:
    [response, after] = logged_in(("POST", "/api/v1/panel/logout", {"headers": PANEL}), STATUS)
    assert response.status_code == 204
    assert f'{panel_auth.SESSION_COOKIE}=""' in response.headers["set-cookie"]
    assert after.status_code == 401


@pytest.mark.usefixtures("configured")
def test_status_of_a_board_that_never_synced() -> None:
    [response] = logged_in(STATUS)
    assert response.status_code == 200
    body = response.json()
    assert body["online"] is False
    assert body["last_seen"] is None
    assert body["relays"] is None
    assert body["pending"] == {"relays": {}, "volume": None}


@pytest.mark.usefixtures("configured")
def test_switching_queues_commands_and_status_shows_them(store: DeviceStateStore) -> None:
    fan, everything, level, status = logged_in(relay("fan", True), relay("all", False), volume(35), STATUS)
    assert fan.status_code == everything.status_code == level.status_code == 202
    assert len(fan.json()["queued"]) == 1
    assert len(everything.json()["queued"]) == 4
    assert status.json()["pending"] == {
        "relays": {"wall": False, "roof": False, "fan": False, "socket": False},
        "volume": 35,
    }
    pending = asyncio.run(store.status()).pending
    assert [(c.kind, c.relay, c.on, c.value) for c in pending] == [
        ("relay", "wall", False, None),
        ("relay", "roof", False, None),
        ("relay", "fan", False, None),
        ("relay", "socket", False, None),
        ("volume", None, None, 35),
    ]


@pytest.mark.usefixtures("configured")
def test_bad_commands_are_rejected() -> None:
    responses = logged_in(
        relay("heater", True),
        ("POST", "/api/v1/panel/relays", {"json": {"relay": "fan"}, "headers": PANEL}),
        volume(101),
        volume(-1),
        ("POST", "/api/v1/panel/volume", {"json": {"value": 50, "extra": 1}, "headers": PANEL}),
    )
    assert [r.status_code for r in responses] == [422] * 5
