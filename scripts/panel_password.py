"""Sets the web panel's password (standard library only).

    python3 scripts/panel_password.py .env

Asks for the password twice (it is not shown), then writes its scrypt hash
and a new session secret into the given .env file, replacing earlier values.
A new secret logs out every open panel session. Load it afterwards with
"docker compose up -d --no-deps api". The password itself is stored nowhere.
"""

import argparse
import getpass
import os
import secrets
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from app.core.panel_auth import MIN_PASSWORD_LENGTH, hash_password  # noqa: E402

HASH_KEY = "ROOM_ASSISTANT_PANEL_PASSWORD_HASH"
SECRET_KEY = "ROOM_ASSISTANT_PANEL_SESSION_SECRET"


def ask_password() -> str:
    first = getpass.getpass("New panel password: ")
    if len(first) < MIN_PASSWORD_LENGTH:
        sys.exit(f"Use at least {MIN_PASSWORD_LENGTH} characters.")
    if getpass.getpass("Same password again: ") != first:
        sys.exit("The two passwords differ; nothing was changed.")
    return first


def write_env(path: Path, values: dict[str, str]) -> None:
    lines = path.read_text(encoding="utf-8").splitlines() if path.exists() else []
    kept = [line for line in lines if line.split("=", 1)[0].strip() not in values]
    kept += [f"{key}={value}" for key, value in values.items()]
    # Write next to the file, then replace it, keeping it private to its owner.
    fd, temp = tempfile.mkstemp(dir=path.parent, prefix=".env.")
    try:
        with os.fdopen(fd, "w", encoding="utf-8") as handle:
            handle.write("\n".join(kept) + "\n")
        os.chmod(temp, 0o600)
        os.replace(temp, path)
    except BaseException:
        Path(temp).unlink(missing_ok=True)
        raise


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("env_file", type=Path, help="the .env file the server reads")
    args = parser.parse_args()
    password = ask_password()
    write_env(args.env_file, {HASH_KEY: hash_password(password), SECRET_KEY: secrets.token_hex(32)})
    print(f"Saved in {args.env_file}. Now run: docker compose up -d --no-deps api")


if __name__ == "__main__":
    main()
