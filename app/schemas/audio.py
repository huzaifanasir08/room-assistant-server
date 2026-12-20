from typing import Literal

from pydantic import BaseModel


class AudioChunkResponse(BaseModel):
    status: Literal["ok"]
    message: str
    device_id: str
    bytes_received: int
