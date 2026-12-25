from typing import Literal
from uuid import UUID

from pydantic import BaseModel, Field


class AssistantAudioReference(BaseModel):
    url: str
    content_type: Literal["audio/wav"]
    sample_rate_hz: int
    channels: Literal[1]
    # ima_adpcm: a WAV with format 0x11, 256-byte blocks (see app.core.adpcm).
    sample_format: Literal["pcm_s16le", "ima_adpcm"]


class AssistantTurnResponse(BaseModel):
    # "completed" carries a reply. With an X-Wake-Word header, "no_wake_word"
    # (wake word required but not heard) and "wake_word_only" (nothing after
    # it) carry only the recognized text: no reply was generated.
    processing_status: Literal["completed", "no_wake_word", "wake_word_only"]
    session_id: UUID | None = None
    turn_id: UUID | None = None
    recognized_text: str
    assistant_text: str | None = None
    audio: AssistantAudioReference | None = None
