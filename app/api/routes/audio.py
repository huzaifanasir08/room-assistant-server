from typing import Annotated

from fastapi import APIRouter, Depends, Header, Request
from fastapi.security import HTTPAuthorizationCredentials, HTTPBearer

from app.config import Settings, get_settings
from app.core.audio import read_pcm16le_body
from app.core.security import verify_device_credentials
from app.schemas.audio import AudioChunkResponse

router = APIRouter(prefix="/api/v1/audio", tags=["audio"])
bearer_scheme = HTTPBearer(auto_error=False)
MAX_AUDIO_CHUNK_BYTES = 64 * 1024


@router.post("/chunk", response_model=AudioChunkResponse)
async def receive_audio_chunk(
    request: Request,
    credentials: Annotated[
        HTTPAuthorizationCredentials | None,
        Depends(bearer_scheme),
    ],
    settings: Annotated[Settings, Depends(get_settings)],
    device_id: Annotated[str | None, Header(alias="X-Device-ID")] = None,
) -> AudioChunkResponse:
    verify_device_credentials(device_id or "", credentials, settings)
    audio = await read_pcm16le_body(
        request,
        max_bytes=MAX_AUDIO_CHUNK_BYTES,
        too_large_detail="Audio chunk exceeds the 64 KiB limit",
        empty_detail="Audio chunk must not be empty",
        invalid_sample_detail="Audio chunk must contain complete 16-bit PCM samples",
    )

    return AudioChunkResponse(
        status="ok",
        message="Audio chunk received",
        device_id=device_id or "",
        bytes_received=len(audio),
    )
