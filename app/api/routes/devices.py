from datetime import UTC, datetime
from typing import Annotated

from fastapi import APIRouter, Depends
from fastapi.security import HTTPAuthorizationCredentials, HTTPBearer

from app.config import Settings, get_settings
from app.core.security import verify_device_credentials
from app.schemas.device import (
    HeartbeatRequest,
    HeartbeatResponse,
    TestMessageRequest,
    TestMessageResponse,
)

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
