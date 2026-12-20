import argparse
import hashlib
import os
import tempfile
from pathlib import Path
from urllib.request import Request, urlopen


MODEL_REVISION = "5359861c739e955e79d9a303bcbc70fb988958b1"
QWEN_REVISION = "9217f5db79a29953eb74d5343926648285ec7e67"
PIPER_REVISION = "c6f97394e50f7b497d4c739188a49a0f1b532767"


ASSETS = (
    (
        "ggml-tiny.en-q5_1.bin",
        f"https://huggingface.co/ggerganov/whisper.cpp/resolve/{MODEL_REVISION}/ggml-tiny.en-q5_1.bin",
        32_166_155,
        "sha256",
        "c77c5766f1cef09b6b7d47f21b546cbddd4157886b3b5d6d4f709e91e66c7c2b",
    ),
    (
        "qwen2.5-0.5b-instruct-q4_k_m.gguf",
        f"https://huggingface.co/Qwen/Qwen2.5-0.5B-Instruct-GGUF/resolve/{QWEN_REVISION}/qwen2.5-0.5b-instruct-q4_k_m.gguf",
        491_400_032,
        "sha256",
        "74a4da8c9fdbcd15bd1f6d01d621410d31c6fc00986f5eb687824e7b93d7a9db",
    ),
    (
        "en_US-libritts-high.onnx",
        f"https://huggingface.co/rhasspy/piper-voices/resolve/{PIPER_REVISION}/en/en_US/libritts/high/en_US-libritts-high.onnx",
        136_673_811,
        "sha256",
        "9127a559e11603f10b366d1a20ac7426826081dbc521de4c2420c57728d73f0f",
    ),
    (
        "en_US-libritts-high.onnx.json",
        f"https://huggingface.co/rhasspy/piper-voices/resolve/{PIPER_REVISION}/en/en_US/libritts/high/en_US-libritts-high.onnx.json",
        20_163,
        "git-sha1",
        "c6e20ff4e4a0317317b3982056d0bef36dd8e6a8",
    ),
    # Faster medium-quality voice, used by docker-compose.local.yml.
    (
        "en_US-lessac-medium.onnx",
        f"https://huggingface.co/rhasspy/piper-voices/resolve/{PIPER_REVISION}/en/en_US/lessac/medium/en_US-lessac-medium.onnx",
        63_201_294,
        "sha256",
        "5efe09e69902187827af646e1a6e9d269dee769f9877d17b16b1b46eeaaf019f",
    ),
    (
        "en_US-lessac-medium.onnx.json",
        f"https://huggingface.co/rhasspy/piper-voices/resolve/{PIPER_REVISION}/en/en_US/lessac/medium/en_US-lessac-medium.onnx.json",
        4_885,
        "git-sha1",
        "c67cea2c9a7a6501d89f7b2cdff411bc49e54a28",
    ),
)


def digest_file(path: Path, algorithm: str, size: int) -> str:
    digest = hashlib.sha1() if algorithm == "git-sha1" else hashlib.sha256()
    if algorithm == "git-sha1":
        digest.update(f"blob {size}\0".encode())
    with path.open("rb") as model_file:
        while chunk := model_file.read(1024 * 1024):
            digest.update(chunk)
    return digest.hexdigest()


def install_asset(
    directory: Path,
    name: str,
    url: str,
    expected_size: int,
    algorithm: str,
    expected_digest: str,
) -> None:
    destination = directory / name
    if destination.is_file() and destination.stat().st_size == expected_size:
        if digest_file(destination, algorithm, expected_size) == expected_digest:
            print(f"verified {name}")
            return

    directory.mkdir(parents=True, exist_ok=True)
    descriptor, temporary_name = tempfile.mkstemp(
        prefix=f".{name}.",
        suffix=".part",
        dir=directory,
    )
    os.close(descriptor)
    temporary = Path(temporary_name)
    try:
        request = Request(
            url,
            headers={"User-Agent": "room-assistant-model-downloader/1.0"},
        )
        with urlopen(request, timeout=60) as response, temporary.open("wb") as target:
            while chunk := response.read(1024 * 1024):
                target.write(chunk)

        size = temporary.stat().st_size
        if size != expected_size:
            raise RuntimeError(f"Unexpected size for {name}: {size}")
        if digest_file(temporary, algorithm, size) != expected_digest:
            raise RuntimeError(f"Checksum verification failed for {name}")
        os.chmod(temporary, 0o644)
        temporary.replace(destination)
        print(f"downloaded and verified {name} ({size} bytes)")
    finally:
        temporary.unlink(missing_ok=True)


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--directory", type=Path, default=Path("/app/models"))
    args = parser.parse_args()

    for asset in ASSETS:
        install_asset(args.directory, *asset)


if __name__ == "__main__":
    main()
