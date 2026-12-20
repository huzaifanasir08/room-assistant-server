import hmac

from fastapi import HTTPException, status
from fastapi.security import HTTPAuthorizationCredentials

from app.config import Settings


def verify_device_credentials(
    device_id: str,
    credentials: HTTPAuthorizationCredentials | None,
    settings: Settings,
) -> None:
    if (
        not settings.device_id
        or settings.device_token is None
        or not settings.device_token.get_secret_value()
    ):
        raise HTTPException(
            status_code=status.HTTP_503_SERVICE_UNAVAILABLE,
            detail="Device authentication is not configured",
        )

    if credentials is None or credentials.scheme.lower() != "bearer":
        raise _unauthorized()

    expected_device_id = settings.device_id.encode("utf-8")
    supplied_device_id = device_id.encode("utf-8")
    expected_token = settings.device_token.get_secret_value().encode("utf-8")
    supplied_token = credentials.credentials.encode("utf-8")

    device_matches = hmac.compare_digest(supplied_device_id, expected_device_id)
    token_matches = hmac.compare_digest(supplied_token, expected_token)
    if not (device_matches and token_matches):
        raise _unauthorized()


def _unauthorized() -> HTTPException:
    return HTTPException(
        status_code=status.HTTP_401_UNAUTHORIZED,
        detail="Invalid device credentials",
        headers={"WWW-Authenticate": "Bearer"},
    )
