from typing import Literal
from uuid import UUID

from pydantic import BaseModel, Field


class AssistantAudioReference(BaseModel):
    url: str
    content_type: Literal["audio/wav"]
    sample_rate_hz: int
    channels: Literal[1]
    sample_format: Literal["pcm_s16le"]


class AssistantTurnResponse(BaseModel):
    processing_status: Literal["completed"]
    session_id: UUID
    turn_id: UUID
    recognized_text: str
    assistant_text: str
    audio: AssistantAudioReference
