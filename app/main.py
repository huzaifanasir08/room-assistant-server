import logging
from collections.abc import AsyncIterator
from contextlib import asynccontextmanager

from fastapi import FastAPI

from app.api.routes.assistant import router as assistant_router
from app.api.routes.audio import router as audio_router
from app.api.routes.devices import router as devices_router
from app.api.routes.health import router as health_router
from app.config import get_settings
from app.core.logging import configure_logging

settings = get_settings()
configure_logging(settings.log_level)
logger = logging.getLogger(__name__)


@asynccontextmanager
async def lifespan(_: FastAPI) -> AsyncIterator[None]:
    logger.info("%s %s started", settings.service_name, settings.version)
    yield


app = FastAPI(title=settings.service_name, version=settings.version, lifespan=lifespan)
app.include_router(health_router)
app.include_router(devices_router)
app.include_router(audio_router)
app.include_router(assistant_router)
