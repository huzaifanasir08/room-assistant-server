import asyncio
import logging
from collections.abc import AsyncIterator
from contextlib import asynccontextmanager

from fastapi import FastAPI

from app.api.routes.assistant import router as assistant_router
from app.api.routes.audio import router as audio_router
from app.api.routes.devices import router as devices_router
from app.api.routes.health import router as health_router
from app.api.routes.panel import router as panel_router
from app.config import get_settings
from app.core.logging import configure_logging
from app.services.assistant import preload_voice

settings = get_settings()
configure_logging(settings.log_level)
logger = logging.getLogger(__name__)


@asynccontextmanager
async def lifespan(_: FastAPI) -> AsyncIterator[None]:
    logger.info("%s %s started", settings.service_name, settings.version)
    # Load the speech voice in the background so the API answers right away.
    preload = asyncio.create_task(asyncio.to_thread(preload_voice, settings))
    yield
    await preload


app = FastAPI(title=settings.service_name, version=settings.version, lifespan=lifespan)
app.include_router(health_router)
app.include_router(devices_router)
app.include_router(audio_router)
app.include_router(assistant_router)
app.include_router(panel_router)
