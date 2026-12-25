"""What the board last reported, and the commands the web panel queued for it.

The board syncs every 2 seconds (POST /api/v1/devices/sync): it reports its
state and picks up the queued commands, acknowledging them in its next sync.
Everything is kept in memory: the API runs as one process, the board reports
again within seconds of a restart, and commands still queued at a restart are
dropped.
"""

import asyncio
import time
from collections.abc import Callable
from dataclasses import dataclass, field
from datetime import UTC, datetime
from typing import Literal

RELAYS = ("wall", "roof", "fan", "socket")
ONLINE_WITHIN_SECONDS = 8.0

CommandKind = Literal["relay", "volume"]


@dataclass(frozen=True)
class DeviceCommand:
    id: int
    kind: CommandKind
    relay: str | None = None
    on: bool | None = None
    value: int | None = None


@dataclass(frozen=True)
class DeviceReport:
    firmware_version: str
    uptime_seconds: int
    wifi_rssi: int
    relays: dict[str, bool]
    volume: int
    awake: bool


@dataclass(frozen=True)
class DeviceStatus:
    online: bool
    last_seen: datetime | None
    seconds_since_seen: float | None
    report: DeviceReport | None
    pending: list[DeviceCommand] = field(default_factory=list)


class DeviceStateStore:
    def __init__(
        self,
        clock: Callable[[], float] = time.monotonic,
        wall_clock: Callable[[], datetime] = lambda: datetime.now(UTC),
    ) -> None:
        self._clock = clock
        self._wall_clock = wall_clock
        self._lock = asyncio.Lock()
        self._report: DeviceReport | None = None
        self._last_sync: float | None = None
        self._last_seen: datetime | None = None
        # At most one waiting command per relay plus one for the volume: a
        # newer one replaces it, so the queue never grows past five.
        self._queue: list[DeviceCommand] = []
        # Ids keep growing across restarts (milliseconds since 1970 at start),
        # so a board that acknowledged a high id before a restart never skips
        # a new command.
        self._last_id = int(wall_clock().timestamp() * 1000)

    async def record_sync(
        self, report: DeviceReport, applied_command_id: int
    ) -> list[DeviceCommand]:
        async with self._lock:
            self._report = report
            self._last_sync = self._clock()
            self._last_seen = self._wall_clock()
            if applied_command_id <= self._last_id:
                self._queue = [c for c in self._queue if c.id > applied_command_id]
            return list(self._queue)

    async def enqueue_relays(self, names: list[str], on: bool) -> list[DeviceCommand]:
        async with self._lock:
            # A newer command for the same relay replaces a waiting one.
            kept = [c for c in self._queue if not (c.kind == "relay" and c.relay in names)]
            added = [
                DeviceCommand(id=self._next_id(), kind="relay", relay=name, on=on)
                for name in names
            ]
            self._queue = kept + added
            return added

    async def enqueue_volume(self, value: int) -> DeviceCommand:
        async with self._lock:
            kept = [c for c in self._queue if c.kind != "volume"]
            command = DeviceCommand(id=self._next_id(), kind="volume", value=value)
            self._queue = [*kept, command]
            return command

    async def status(self) -> DeviceStatus:
        async with self._lock:
            since = None if self._last_sync is None else self._clock() - self._last_sync
            return DeviceStatus(
                online=since is not None and since <= ONLINE_WITHIN_SECONDS,
                last_seen=self._last_seen,
                seconds_since_seen=since,
                report=self._report,
                pending=list(self._queue),
            )

    def _next_id(self) -> int:
        self._last_id += 1
        return self._last_id


device_state = DeviceStateStore()


def get_device_state() -> DeviceStateStore:
    return device_state
