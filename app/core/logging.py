import logging
import logging.config

# The board syncs every 2 seconds; a successful sync is not worth a log line
# (about 30,000 a day). Failed ones are still logged.
QUIET_PATHS = frozenset({"/api/v1/devices/sync"})


class QuietSyncFilter(logging.Filter):
    def filter(self, record: logging.LogRecord) -> bool:
        # uvicorn's access record: (client, method, path, http version, status)
        args = record.args
        if isinstance(args, tuple) and len(args) == 5:
            return not (args[2] in QUIET_PATHS and args[4] == 200)
        return True


def configure_logging(log_level: str) -> None:
    logging.config.dictConfig(
        {
            "version": 1,
            "disable_existing_loggers": False,
            "formatters": {
                "standard": {
                    "format": "%(asctime)s %(levelname)s %(name)s: %(message)s",
                },
            },
            "handlers": {
                "console": {
                    "class": "logging.StreamHandler",
                    "formatter": "standard",
                },
            },
            "root": {
                "handlers": ["console"],
                "level": log_level,
            },
        }
    )
    access = logging.getLogger("uvicorn.access")
    if not any(isinstance(f, QuietSyncFilter) for f in access.filters):
        access.addFilter(QuietSyncFilter())
