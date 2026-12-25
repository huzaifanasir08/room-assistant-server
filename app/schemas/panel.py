from datetime import datetime
from typing import Annotated, Literal

from pydantic import BaseModel, ConfigDict, Field

RelayName = Literal["wall", "roof", "fan", "socket"]


class LoginRequest(BaseModel):
    model_config = ConfigDict(extra="forbid")

    password: Annotated[str, Field(min_length=1, max_length=256)]


class RelayRequest(BaseModel):
    model_config = ConfigDict(extra="forbid")

    relay: RelayName | Literal["all"]
    on: bool


class VolumeRequest(BaseModel):
    model_config = ConfigDict(extra="forbid")

    value: Annotated[int, Field(ge=0, le=100)]


class QueuedResponse(BaseModel):
    queued: list[int]


class PendingState(BaseModel):
    relays: dict[RelayName, bool]
    volume: int | None


class PanelStatusResponse(BaseModel):
    online: bool
    last_seen: datetime | None
    seconds_since_seen: float | None
    firmware_version: str | None
    uptime_seconds: int | None
    wifi_rssi: int | None
    awake: bool | None
    relays: dict[RelayName, bool] | None
    volume: int | None
    pending: PendingState
