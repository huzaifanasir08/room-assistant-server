from datetime import datetime
from typing import Annotated, Literal

from pydantic import BaseModel, ConfigDict, Field, StringConstraints

DeviceId = Annotated[
    str,
    StringConstraints(
        strip_whitespace=True,
        min_length=1,
        max_length=64,
        pattern=r"^[A-Za-z0-9][A-Za-z0-9._-]*$",
    ),
]


class DeviceRequest(BaseModel):
    model_config = ConfigDict(extra="forbid")

    device_id: DeviceId


class HeartbeatRequest(DeviceRequest):
    firmware_version: Annotated[
        str,
        StringConstraints(strip_whitespace=True, min_length=1, max_length=32),
    ]
    uptime_seconds: Annotated[int, Field(ge=0)]
    wifi_rssi: Annotated[int, Field(ge=-127, le=0)]


class HeartbeatResponse(BaseModel):
    status: Literal["ok"]
    message: str
    device_id: str
    server_time: datetime


class RelayStates(BaseModel):
    model_config = ConfigDict(extra="forbid")

    wall: bool
    roof: bool
    fan: bool
    socket: bool


Volume = Annotated[int, Field(ge=0, le=100)]


class SyncRequest(HeartbeatRequest):
    relays: RelayStates
    volume: Volume
    awake: bool
    # The highest panel command id the board has carried out (0 after a boot).
    applied_command_id: Annotated[int, Field(ge=0)]


class DeviceCommandOut(BaseModel):
    id: int
    kind: Literal["relay", "volume"]
    relay: Literal["wall", "roof", "fan", "socket"] | None = None
    on: bool | None = None
    value: int | None = None


class SyncResponse(BaseModel):
    commands: list[DeviceCommandOut]
    server_time: datetime


class TestMessageRequest(DeviceRequest):
    message: Annotated[
        str,
        StringConstraints(strip_whitespace=True, min_length=1, max_length=256),
    ]


class TestMessageResponse(BaseModel):
    status: Literal["ok"]
    device_id: str
    received_message: str
    reply: str
