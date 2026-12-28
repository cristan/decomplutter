"""Decomplutter Android AOT input selection and provenance."""

from __future__ import annotations

from dataclasses import dataclass
import hashlib
from pathlib import Path
import shutil
from typing import BinaryIO
import zipfile

LIBRARY_DIRECTORY = Path("lib/arm64-v8a")
LIBRARY_NAMES = ("libapp.so", "libflutter.so")


@dataclass
class AndroidLibrary:
    sha256: str
    sources: list[str]


def stream_sha256(stream: BinaryIO) -> str:
    digest = hashlib.sha256()
    for block in iter(lambda: stream.read(1024 * 1024), b""):
        digest.update(block)
    return digest.hexdigest()


def sha256(path: Path) -> str:
    with path.open("rb") as stream:
        return stream_sha256(stream)


def extract_android_libraries(
    apks: list[Path], output: Path
) -> dict[str, AndroidLibrary]:
    """Extract the two AOT libraries, retaining provenance for identical copies."""
    output.mkdir(parents=True, exist_ok=True)
    libraries: dict[str, AndroidLibrary] = {}
    expected = {(LIBRARY_DIRECTORY / name).as_posix(): name for name in LIBRARY_NAMES}

    for apk in apks:
        with zipfile.ZipFile(apk) as archive:
            seen: set[str] = set()
            for entry in archive.infolist():
                name = expected.get(entry.filename)
                if name is None:
                    continue
                source = f"{apk}!/{entry.filename}"
                if name in seen:
                    raise ValueError(f"APK contains a duplicate library entry : {source}")
                seen.add(name)
                if name not in libraries:
                    path = output / name
                    with archive.open(entry) as src, path.open("xb") as dst:
                        shutil.copyfileobj(src, dst)
                    libraries[name] = AndroidLibrary(sha256(path), [source])
                else:
                    prior = libraries[name]
                    with archive.open(entry) as src:
                        digest = stream_sha256(src)
                    if digest != prior.sha256:
                        raise ValueError(f"split APK library contents conflict : {prior.sources[0]} and {source}")
                    prior.sources.append(source)

    missing = [(LIBRARY_DIRECTORY / name).as_posix() for name in LIBRARY_NAMES if name not in libraries]
    if missing:
        raise ValueError(f"APK or split APK is missing an analysis library : {', '.join(missing)}")
    return libraries


def inspect_android_library(path: Path) -> str:
    """Check the ELF class, byte order and machine needed by the Android analyzer."""
    with path.open("rb") as stream:
        header = stream.read(64)
    if (
        len(header) != 64
        or header[:7] != b"\x7fELF\x02\x01\x01"
        or int.from_bytes(header[18:20], "little") != 183
    ):
        raise ValueError(f"{path.name} is not an ELF64 AArch64 input required by the Android analyzer")
    return "ELF64 AArch64"
