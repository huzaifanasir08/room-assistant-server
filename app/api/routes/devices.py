from datetime import UTC, datetime
from typing import Annotated

from fastapi import APIRouter, Depends
from fastapi.security import HTTPAuthorizationCredentials, HTTPBearer

from app.config import Settings, get_settings
from app.core.security import verify_device_credentials
from app.schemas.device import (
    DeviceCommandOut,
    HeartbeatRequest,
    HeartbeatResponse,
    SyncRequest,
    SyncResponse,
    TestMessageRequest,
    TestMessageResponse,
)
from app.services.device_state import DeviceReport, DeviceStateStore, get_device_state

router = APIRouter(prefix="/api/v1/devices", tags=["devices"])
bearer_scheme = HTTPBearer(auto_error=False)


@router.post("/heartbeat", response_model=HeartbeatResponse)
async def receive_heartbeat(
    request: HeartbeatRequest,
    credentials: Annotated[
        HTTPAuthorizationCredentials | None,
        Depends(bearer_scheme),
    ],
    settings: Annotated[Settings, Depends(get_settings)],
) -> HeartbeatResponse:
    verify_device_credentials(request.device_id, credentials, settings)
    return HeartbeatResponse(
        status="ok",
        message="Heartbeat received",
        device_id=request.device_id,
        server_time=datetime.now(UTC),
    )


@router.post("/sync", response_model=SyncResponse)
async def sync_device(
    request: SyncRequest,
    credentials: Annotated[
        HTTPAuthorizationCredentials | None,
        Depends(bearer_scheme),
    ],
    settings: Annotated[Settings, Depends(get_settings)],
    store: Annotated[DeviceStateStore, Depends(get_device_state)],
) -> SyncResponse:
    """The board's state for the web panel, and the panel's commands for it."""
    verify_device_credentials(request.device_id, credentials, settings)
    report = DeviceReport(
        firmware_version=request.firmware_version,
        uptime_seconds=request.uptime_seconds,
        wifi_rssi=request.wifi_rssi,
        relays=request.relays.model_dump(),
        volume=request.volume,
        awake=request.awake,
    )
    commands = await store.record_sync(report, request.applied_command_id)
    return SyncResponse(
        commands=[
            DeviceCommandOut(id=c.id, kind=c.kind, relay=c.relay, on=c.on, value=c.value)
            for c in commands
        ],
        server_time=datetime.now(UTC),
    )


@router.post("/test-message", response_model=TestMessageResponse)
async def receive_test_message(
    request: TestMessageRequest,
    credentials: Annotated[
        HTTPAuthorizationCredentials | None,
        Depends(bearer_scheme),
    ],
    settings: Annotated[Settings, Depends(get_settings)],
) -> TestMessageResponse:
    verify_device_credentials(request.device_id, credentials, settings)
    return TestMessageResponse(
        status="ok",
        device_id=request.device_id,
        received_message=request.message,
        reply="Hello! VPS communication is working.",
    )
