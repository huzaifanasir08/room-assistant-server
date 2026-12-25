from functools import lru_cache
from typing import Literal

from pydantic import SecretStr
from pydantic_settings import BaseSettings, SettingsConfigDict


class Settings(BaseSettings):
    service_name: str = "room-assistant"
    version: str = "1.0.0"
    log_level: Literal["CRITICAL", "ERROR", "WARNING", "INFO", "DEBUG"] = "INFO"
    device_id: str | None = None
    device_token: SecretStr | None = None
    whisper_binary: str = "/usr/local/bin/whisper-cli"
    whisper_model_path: str = "/app/models/ggml-tiny.en-q5_1.bin"
    whisper_threads: int = 2
    whisper_timeout_seconds: int = 60
    llm_base_url: str = "http://llm:8080"
    llm_timeout_seconds: int = 30
    piper_model_path: str = "/app/models/en_US-libritts-high.onnx"
    piper_timeout_seconds: int = 60
    # Web panel (scripts/panel_password.py writes both); without them the
    # panel's routes answer 503.
    panel_password_hash: SecretStr | None = None
    panel_session_secret: SecretStr | None = None

    model_config = SettingsConfigDict(
        env_prefix="ROOM_ASSISTANT_",
        env_file=".env",
        env_file_encoding="utf-8",
        extra="ignore",
    )


@lru_cache
def get_settings() -> Settings:
    return Settings()
