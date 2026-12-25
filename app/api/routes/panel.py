"""Web control panel: a password-protected page that switches the relays,
sets the speaker volume and shows whether the board is online.

The server can't reach the board, so commands are queued here and the board
picks them up in its next sync (every 2 seconds, routes/devices.py).
"""

import asyncio
import time
from pathlib import Path
from typing import Annotated

from fastapi import APIRouter, Depends, HTTPException, Request, Response, status
from fastapi.responses import HTMLResponse

from app.config import Settings, get_settings
from app.core import panel_auth
from app.core.panel_auth import LoginLimiter, get_login_limiter
from app.schemas.panel import (
    LoginRequest,
    PanelStatusResponse,
    PendingState,
    QueuedResponse,
    RelayRequest,
    VolumeRequest,
)
from app.services.device_state import RELAYS, DeviceStateStore, get_device_state

router = APIRouter(tags=["panel"])

PAGE = Path(__file__).resolve().parents[2] / "static" / "panel.html"
PANEL_HEADER = "X-Panel-Request"
PAGE_HEADERS = {
    "Content-Security-Policy": (
        "default-src 'none'; script-src 'unsafe-inline'; style-src 'unsafe-inline'; "
        "connect-src 'self'; img-src 'self' data:; base-uri 'none'; form-action 'none'; "
        "frame-ancestors 'none'"
    ),
    "X-Frame-Options": "DENY",
    "X-Content-Type-Options": "nosniff",
    "Referrer-Policy": "no-referrer",
    "Cache-Control": "no-store",
}


def panel_secrets(
    settings: Annotated[Settings, Depends(get_settings)],
) -> tuple[str, str]:
    """The password hash and session secret; 503 until both are set."""
    password_hash = settings.panel_password_hash
    secret = settings.panel_session_secret
    hash_value = password_hash.get_secret_value() if password_hash else ""
    secret_value = secret.get_secret_value() if secret else ""
    if not panel_auth.is_password_hash(hash_value) or len(secret_value) < panel_auth.MIN_SECRET_LENGTH:
        raise HTTPException(
            status_code=status.HTTP_503_SERVICE_UNAVAILABLE,
            detail="The panel password is not set: run scripts/panel_password.py on the server",
        )
    return hash_value, secret_value


def panel_request(request: Request) -> None:
    """Changes come only from the panel's own scripts: a page on another site
    can't add this header without a CORS preflight, which is never allowed."""
    if request.headers.get(PANEL_HEADER) != "1":
        raise HTTPException(status_code=status.HTTP_403_FORBIDDEN, detail="Missing panel header")


def panel_session(
    request: Request,
    secrets: Annotated[tuple[str, str], Depends(panel_secrets)],
) -> None:
    cookie = request.cookies.get(panel_auth.SESSION_COOKIE)
    if not panel_auth.session_is_valid(cookie, secrets[1], time.time()):
        raise HTTPException(status_code=status.HTTP_401_UNAUTHORIZED, detail="Log in first")


Session = Depends(panel_session)
FromPanel = Depends(panel_request)


@router.get("/panel", response_class=HTMLResponse, include_in_schema=False)
async def panel_page() -> HTMLResponse:
    return HTMLResponse(PAGE.read_text(encoding="utf-8"), headers=PAGE_HEADERS)


@router.post("/api/v1/panel/login", status_code=status.HTTP_204_NO_CONTENT, dependencies=[FromPanel])
async def login(
    body: LoginRequest,
    response: Response,
    secrets: Annotated[tuple[str, str], Depends(panel_secrets)],
    limiter: Annotated[LoginLimiter, Depends(get_login_limiter)],
) -> None:
    now = time.monotonic()
    wait = limiter.locked_for(now)
    if wait > 0:
        raise HTTPException(
            status_code=status.HTTP_429_TOO_MANY_REQUESTS,
            detail="Too many wrong passwords; try again later",
            headers={"Retry-After": str(int(wait) + 1)},
        )
    password_hash, secret = secrets
    # scrypt takes tens of milliseconds of CPU: off the event loop.
    if not await asyncio.to_thread(panel_auth.verify_password, body.password, password_hash):
        limiter.record_failure(now)
        raise HTTPException(status_code=status.HTTP_401_UNAUTHORIZED, detail="Wrong password")
    limiter.reset()
    response.set_cookie(
        panel_auth.SESSION_COOKIE,
        panel_auth.make_session(secret, time.time()),
        max_age=panel_auth.SESSION_SECONDS,
        path="/",
        secure=True,
        httponly=True,
        samesite="strict",
    )


@router.post("/api/v1/panel/logout", status_code=status.HTTP_204_NO_CONTENT, dependencies=[FromPanel])
async def logout(response: Response) -> None:
    response.delete_cookie(
        panel_auth.SESSION_COOKIE, path="/", secure=True, httponly=True, samesite="strict"
    )


@router.get("/api/v1/panel/status", response_model=PanelStatusResponse, dependencies=[Session])
async def panel_status(
    store: Annotated[DeviceStateStore, Depends(get_device_state)],
) -> PanelStatusResponse:
    state = await store.status()
    report = state.report
    pending_relays = {c.relay: bool(c.on) for c in state.pending if c.kind == "relay" and c.relay}
    pending_volume = next((c.value for c in state.pending if c.kind == "volume"), None)
    return PanelStatusResponse(
        online=state.online,
        last_seen=state.last_seen,
        seconds_since_seen=state.seconds_since_seen,
        firmware_version=report.firmware_version if report else None,
        uptime_seconds=report.uptime_seconds if report else None,
        wifi_rssi=report.wifi_rssi if report else None,
        awake=report.awake if report else None,
        relays=report.relays if report else None,
        volume=report.volume if report else None,
        pending=PendingState(relays=pending_relays, volume=pending_volume),
    )


@router.post(
    "/api/v1/panel/relays",
    response_model=QueuedResponse,
    status_code=status.HTTP_202_ACCEPTED,
    dependencies=[FromPanel, Session],
)
async def switch_relays(
    body: RelayRequest,
    store: Annotated[DeviceStateStore, Depends(get_device_state)],
) -> QueuedResponse:
    names = list(RELAYS) if body.relay == "all" else [body.relay]
    commands = await store.enqueue_relays(names, body.on)
    return QueuedResponse(queued=[c.id for c in commands])


@router.post(
    "/api/v1/panel/volume",
    response_model=QueuedResponse,
    status_code=status.HTTP_202_ACCEPTED,
    dependencies=[FromPanel, Session],
)
async def set_volume(
    body: VolumeRequest,
    store: Annotated[DeviceStateStore, Depends(get_device_state)],
) -> QueuedResponse:
    command = await store.enqueue_volume(body.value)
    return QueuedResponse(queued=[command.id])
