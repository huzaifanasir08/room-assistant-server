"""Builds srmodels.bin, the on-board speech models for the ESP-SR library.

    python firmware/tools/build_srmodels.py            # build only
    python firmware/tools/build_srmodels.py --install  # also for Arduino IDE uploads

Arduino core 4.0.0 ships the ESP-SR 2.6.2 library but no model file, so this
script makes one from Espressif's esp-sr 2.6.2 release:

- wn9_alexa       wake word "Alexa" (WakeNet9)
- mn7_en          English command recognition (MultiNet7), used offline
- fst             command list files MultiNet7 loads at start (esp-sr's
                  movemodel.py adds it for every MultiNet6/7 build)
- vadnet1_medium  voice activity detection, as the core was configured

It downloads the release once (about 190 MB, kept in firmware/srmodels/),
checks every model file against Espressif's published SHA-256 checksums, and
writes firmware/srmodels/srmodels.bin (about 3.3 MB). The file is flashed to
the "model" partition of the "ESP SR 16M" partition scheme at 0xC10000.

With --install it also copies srmodels.bin to where the Arduino core's upload
step looks for it (<esp32s3-libs>/esp_sr/srmodels.bin), so a normal Arduino
IDE upload with the "ESP SR 16M" partition scheme flashes the models too.
Rerun with --install after updating the ESP32 core.

The models are under the ESPRESSIF MIT License (use on Espressif chips); the
license is copied next to srmodels.bin.
"""

import argparse
import hashlib
import json
import os
import shutil
import struct
import sys
import urllib.request
import zipfile
from pathlib import Path

VERSION = "2.6.2"
BASE_URL = f"https://components-file.espressif.com/components/espressif/esp-sr/{VERSION}"
ZIP_URL = f"{BASE_URL}/espressif__esp-sr-v{VERSION}.zip"
CHECKSUMS_URL = f"{BASE_URL}/CHECKSUMS.json"
MODELS = {
    "wn9_alexa": "model/wakenet_model/wn9_alexa",
    "mn7_en": "model/multinet_model/mn7_en",
    "fst": "model/multinet_model/fst",
    "vadnet1_medium": "model/vadnet_model/vadnet1_medium",
}
MODEL_PARTITION_BYTES = 0x3E0000  # "model" in tools/partitions/esp_sr_16.csv
OUT_DIR = Path(__file__).resolve().parents[1] / "srmodels"
CORE_VERSION = "4.0.0"


def core_model_path() -> Path:
    base = Path(os.environ.get("LOCALAPPDATA", Path.home() / ".arduino15"))
    arduino15 = base / "Arduino15" if (base / "Arduino15").exists() else Path.home() / ".arduino15"
    return arduino15 / "packages/esp32/tools/esp32s3-libs" / CORE_VERSION / "esp_sr/srmodels.bin"


def download(url: str, path: Path) -> None:
    print(f"Downloading {url} ...")
    with urllib.request.urlopen(url, timeout=60) as response, open(path, "wb") as out:
        while chunk := response.read(1 << 20):
            out.write(chunk)


def pack_name(name: str) -> bytes:
    encoded = name.encode("ascii")
    if len(encoded) > 32:
        raise ValueError(f"name too long for the model header: {name}")
    return encoded.ljust(32, b"\0")


def pack_models(models: dict[str, dict[str, bytes]]) -> bytes:
    """Same layout as esp-sr's model/pack_model.py.

    u32 model count; per model: char[32] name, u32 file count, then per file
    char[32] name, u32 offset, u32 length; then all file contents in order.
    """
    file_count = sum(len(files) for files in models.values())
    header_len = 4 + len(models) * (32 + 4) + file_count * (32 + 4 + 4)
    header = struct.pack("<I", len(models))
    data = b""
    for model_name, files in models.items():
        header += pack_name(model_name) + struct.pack("<I", len(files))
        for file_name, content in files.items():
            header += pack_name(file_name) + struct.pack("<II", header_len + len(data), len(content))
            data += content
    assert len(header) == header_len
    return header + data


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--install", action="store_true",
                        help="copy srmodels.bin into the ESP32 core for Arduino IDE uploads")
    args = parser.parse_args()
    OUT_DIR.mkdir(parents=True, exist_ok=True)
    archive = OUT_DIR / f"esp-sr-v{VERSION}.zip"
    if not archive.exists():
        download(ZIP_URL, archive)
    checksum_file = OUT_DIR / f"esp-sr-v{VERSION}-CHECKSUMS.json"
    if not checksum_file.exists():
        download(CHECKSUMS_URL, checksum_file)
    checksums = {entry["path"]: entry["hash"]
                 for entry in json.loads(checksum_file.read_text())["files"]}

    models: dict[str, dict[str, bytes]] = {}
    with zipfile.ZipFile(archive) as release:
        for model_name, folder in MODELS.items():
            files = {}
            for entry in sorted(release.namelist()):
                if not entry.startswith(folder + "/") or entry.endswith("/"):
                    continue
                content = release.read(entry)
                expected = checksums.get(entry)
                if expected is None or hashlib.sha256(content).hexdigest() != expected:
                    sys.exit(f"Checksum mismatch or missing for {entry}; delete {archive} and retry.")
                files[entry.rsplit("/", 1)[1]] = content
            if not files or (model_name != "fst" and "_MODEL_INFO_" not in files):
                sys.exit(f"{folder} is not a model folder in esp-sr {VERSION}.")
            models[model_name] = files
            info = files.get("_MODEL_INFO_", b"command lists").decode(errors="replace").strip()
            info = info.splitlines()[-1]
            print(f"  {model_name:15} {sum(map(len, files.values())):>9,} bytes  ({info})")
        (OUT_DIR / "LICENSE-esp-sr.txt").write_bytes(release.read("LICENSE"))

    packed = pack_models(models)
    if len(packed) > MODEL_PARTITION_BYTES:
        sys.exit(f"srmodels.bin is {len(packed):,} bytes, over the {MODEL_PARTITION_BYTES:,}-byte partition.")
    out = OUT_DIR / "srmodels.bin"
    out.write_bytes(packed)
    print(f"Wrote {out} ({len(packed):,} bytes, sha256 {hashlib.sha256(packed).hexdigest()[:16]}...)")
    if args.install:
        target = core_model_path()
        if not target.parent.parent.exists():
            sys.exit(f"ESP32 core {CORE_VERSION} not found at {target.parent.parent}.")
        target.parent.mkdir(exist_ok=True)
        shutil.copyfile(out, target)
        print(f"Installed for Arduino IDE uploads: {target}")


if __name__ == "__main__":
    main()
