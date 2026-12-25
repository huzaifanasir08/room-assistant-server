"""Password and session handling for the web panel (standard library only).

The password is stored only as an scrypt hash,
"scrypt:<n>:<r>:<p>:<salt hex>:<hash hex>" (colons, so Docker Compose leaves
it alone). A session is a cookie "<expiry>.<HMAC-SHA256 of expiry>" signed
with the panel's session secret; changing the secret ends every session.
"""

import hashlib
import hmac
import secrets
from collections import deque

SESSION_COOKIE = "ra_panel"
SESSION_SECONDS = 7 * 24 * 3600
MIN_PASSWORD_LENGTH = 10
MIN_SECRET_LENGTH = 32

SCRYPT_N = 2**14
SCRYPT_R = 8
SCRYPT_P = 1
SCRYPT_LENGTH = 32

MAX_FAILURES = 5
FAILURE_WINDOW_SECONDS = 600.0
LOCKOUT_SECONDS = 600.0


def hash_password(password: str, *, salt: bytes | None = None) -> str:
    salt = secrets.token_bytes(16) if salt is None else salt
    digest = hashlib.scrypt(
        password.encode("utf-8"),
        salt=salt,
        n=SCRYPT_N,
        r=SCRYPT_R,
        p=SCRYPT_P,
        dklen=SCRYPT_LENGTH,
    )
    return f"scrypt:{SCRYPT_N}:{SCRYPT_R}:{SCRYPT_P}:{salt.hex()}:{digest.hex()}"


def verify_password(password: str, encoded: str) -> bool:
    try:
        scheme, n, r, p, salt_hex, digest_hex = encoded.split(":")
        if scheme != "scrypt":
            return False
        expected = bytes.fromhex(digest_hex)
        digest = hashlib.scrypt(
            password.encode("utf-8"),
            salt=bytes.fromhex(salt_hex),
            n=int(n),
            r=int(r),
            p=int(p),
            dklen=len(expected),
            maxmem=64 * 1024 * 1024,
        )
    except (ValueError, TypeError):
        return False
    return hmac.compare_digest(digest, expected)


def is_password_hash(encoded: str) -> bool:
    parts = encoded.split(":")
    return len(parts) == 6 and parts[0] == "scrypt"


def make_session(secret: str, now: float) -> str:
    expiry = str(int(now) + SESSION_SECONDS)
    return f"{expiry}.{_sign(secret, expiry)}"


def session_is_valid(cookie: str | None, secret: str, now: float) -> bool:
    if not cookie or "." not in cookie:
        return False
    expiry, signature = cookie.split(".", 1)
    if not expiry.isdigit() or not hmac.compare_digest(signature, _sign(secret, expiry)):
        return False
    return int(expiry) > now


def _sign(secret: str, value: str) -> str:
    return hmac.new(secret.encode("utf-8"), value.encode("utf-8"), hashlib.sha256).hexdigest()


class LoginLimiter:
    """Locks logins for a while after repeated wrong passwords (all clients
    together: there is one panel user, and Nginx limits each address too)."""

    def __init__(self) -> None:
        self._failures: deque[float] = deque()
        self._locked_until = 0.0

    def locked_for(self, now: float) -> float:
        return max(0.0, self._locked_until - now)

    def record_failure(self, now: float) -> None:
        self._failures.append(now)
        while self._failures and now - self._failures[0] > FAILURE_WINDOW_SECONDS:
            self._failures.popleft()
        if len(self._failures) >= MAX_FAILURES:
            self._locked_until = now + LOCKOUT_SECONDS
            self._failures.clear()

    def reset(self) -> None:
        self._failures.clear()
        self._locked_until = 0.0


login_limiter = LoginLimiter()


def get_login_limiter() -> LoginLimiter:
    return login_limiter
