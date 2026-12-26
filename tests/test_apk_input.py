from __future__ import annotations

from pathlib import Path
import zipfile

import pytest

from apk_input import extract_android_libraries, inspect_android_library


def make_elf(machine: int = 183) -> bytes:
    header = bytearray(64)
    header[:7] = b"\x7fELF\x02\x01\x01"
    header[18:20] = machine.to_bytes(2, "little")
    return bytes(header)


def write_apk(path: Path, app: bytes, flutter: bytes) -> None:
    with zipfile.ZipFile(path, "w") as archive:
        archive.writestr("lib/arm64-v8a/libapp.so", app)
        archive.writestr("lib/arm64-v8a/libflutter.so", flutter)


def test_extracts_matching_split_libraries_and_preserves_sources(tmp_path: Path) -> None:
    base = tmp_path / "base.apk"
    split = tmp_path / "split.apk"
    write_apk(base, b"app", b"flutter")
    write_apk(split, b"app", b"flutter")

    result = extract_android_libraries([base, split], tmp_path / "libs")

    assert set(result) == {"libapp.so", "libflutter.so"}
    assert result["libapp.so"].sources == [
        f"{base}!/lib/arm64-v8a/libapp.so",
        f"{split}!/lib/arm64-v8a/libapp.so",
    ]


def test_rejects_conflicting_split_library(tmp_path: Path) -> None:
    base = tmp_path / "base.apk"
    split = tmp_path / "split.apk"
    write_apk(base, b"app-a", b"flutter")
    write_apk(split, b"app-b", b"flutter")

    with pytest.raises(ValueError, match="contents conflict"):
        extract_android_libraries([base, split], tmp_path / "libs")


def test_validates_android_machine(tmp_path: Path) -> None:
    path = tmp_path / "libapp.so"
    path.write_bytes(make_elf())
    assert inspect_android_library(path) == "ELF64 AArch64"

    path.write_bytes(make_elf(62))
    with pytest.raises(ValueError, match="AArch64"):
        inspect_android_library(path)
