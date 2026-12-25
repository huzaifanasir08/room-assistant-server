from http import HTTPStatus
from typing import Annotated
from uuid import UUID

from fastapi import (
    APIRouter,
    Depends,
    Header,
    HTTPException,
    Request,
    Response,
    status,
)
from fastapi.security import HTTPAuthorizationCredentials, HTTPBearer

from app.config import Settings, get_settings
from app.core.audio import read_pcm16le_body
from app.core.security import verify_device_credentials
from app.schemas.assistant import AssistantTurnResponse
from app.services.assistant import (
    AssistantBusyError,
    AssistantSupersededError,
    AssistantModelUnavailableError,
    AssistantNoSpeechError,
    AssistantService,
    AssistantSessionNotFoundError,
    AssistantTimeoutError,
    ReplyAudioFormat,
    WakeWordMode,
)

router = APIRouter(prefix="/api/v1/assistant", tags=["assistant"])
bearer_scheme = HTTPBearer(auto_error=False)
MAX_TURN_AUDIO_BYTES = 960_000


def get_assistant_service(request: Request) -> AssistantService:
    service = getattr(request.app.state, "assistant_service", None)
    if service is None:
        service = AssistantService(get_settings())
        request.app.state.assistant_service = service
    return service


@router.post("/turn", response_model=AssistantTurnResponse)
async def assistant_turn(
    request: Request,
    credentials: Annotated[
        HTTPAuthorizationCredentials | None,
        Depends(bearer_scheme),
    ],
    settings: Annotated[Settings, Depends(get_settings)],
    service: Annotated[AssistantService, Depends(get_assistant_service)],
    device_id: Annotated[str | None, Header(alias="X-Device-ID")] = None,
    session_id: Annotated[str | None, Header(alias="X-Session-ID")] = None,
    wake_word: Annotated[str | None, Header(alias="X-Wake-Word")] = None,
    reply_audio: Annotated[str | None, Header(alias="X-Reply-Audio")] = None,
) -> AssistantTurnResponse:
    authenticated_device_id = device_id or ""
    verify_device_credentials(authenticated_device_id, credentials, settings)

    # X-Wake-Word: required -> reply only if the transcript opens with the wake
    # phrase (a sleeping device); optional -> strip a leading wake phrase.
    wake_word_mode: WakeWordMode = "off"
    if wake_word is not None:
        if wake_word not in ("required", "optional"):
            raise HTTPException(
                status_code=HTTPStatus.UNPROCESSABLE_ENTITY,
                detail="X-Wake-Word must be 'required' or 'optional'",
            )
        wake_word_mode = "required" if wake_word == "required" else "optional"

    # X-Reply-Audio: ima-adpcm -> the reply audio is 16 kHz IMA ADPCM instead
    # of Piper's PCM WAV (for the ESP32's slow link).
    reply_format: ReplyAudioFormat = "wav"
    if reply_audio is not None:
        if reply_audio != "ima-adpcm":
            raise HTTPException(
                status_code=HTTPStatus.UNPROCESSABLE_ENTITY,
                detail="X-Reply-Audio must be 'ima-adpcm'",
            )
        reply_format = "ima-adpcm"

    requested_session_id: UUID | None = None
    if session_id is not None:
        try:
            requested_session_id = UUID(session_id)
        except ValueError as error:
            raise HTTPException(
                status_code=HTTPStatus.UNPROCESSABLE_ENTITY,
                detail="X-Session-ID must be a UUID",
            ) from error

    audio = await read_pcm16le_body(
        request,
        max_bytes=MAX_TURN_AUDIO_BYTES,
        too_large_detail="Audio turn exceeds the 960000-byte limit",
        allow_adpcm=True,
    )
    try:
        result = await service.process_turn(
            device_id=authenticated_device_id,
            audio=audio,
            requested_session_id=requested_session_id,
            wake_word=wake_word_mode,
            reply_format=reply_format,
        )
    except AssistantBusyError as error:
        raise HTTPException(
            status_code=status.HTTP_503_SERVICE_UNAVAILABLE,
            detail="Assistant is busy; retry shortly",
            headers={"Retry-After": "5"},
        ) from error
    except AssistantSupersededError as error:
        raise HTTPException(
            status_code=status.HTTP_409_CONFLICT,
            detail="Superseded by a newer turn from this device",
        ) from error
    except AssistantSessionNotFoundError as error:
        raise HTTPException(
            status_code=status.HTTP_404_NOT_FOUND,
            detail="Conversation session was not found or has expired",
        ) from error
    except AssistantNoSpeechError as error:
        raise HTTPException(
            status_code=HTTPStatus.UNPROCESSABLE_ENTITY,
            detail="No usable speech was recognized",
        ) from error
    except AssistantTimeoutError as error:
        raise HTTPException(
            status_code=status.HTTP_504_GATEWAY_TIMEOUT,
            detail="Assistant processing timed out",
        ) from error
    except AssistantModelUnavailableError as error:
        raise HTTPException(
            status_code=status.HTTP_503_SERVICE_UNAVAILABLE,
            detail="Assistant processing is unavailable",
        ) from error

    return AssistantTurnResponse.model_validate(result)


@router.get("/turns/{turn_id}/audio")
async def get_assistant_audio(
    turn_id: UUID,
    credentials: Annotated[
        HTTPAuthorizationCredentials | None,
        Depends(bearer_scheme),
    ],
    settings: Annotated[Settings, Depends(get_settings)],
    service: Annotated[AssistantService, Depends(get_assistant_service)],
    device_id: Annotated[str | None, Header(alias="X-Device-ID")] = None,
) -> Response:
    authenticated_device_id = device_id or ""
    verify_device_credentials(authenticated_device_id, credentials, settings)

    cached = service.get_audio(
        turn_id=turn_id,
        device_id=authenticated_device_id,
    )
    if cached is None:
        raise HTTPException(
            status_code=HTTPStatus.NOT_FOUND,
            detail="Audio response was not found or has expired",
        )

    return Response(
        content=cached.data,
        media_type="audio/wav",
        headers={
            "Cache-Control": "no-store",
            "X-Audio-Sample-Rate": str(cached.sample_rate_hz),
            "X-Audio-Channels": "1",
            "X-Audio-Sample-Format": cached.sample_format,
        },
    )
