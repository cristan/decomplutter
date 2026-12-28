from __future__ import annotations

from pathlib import Path
import shutil
import struct
import subprocess

import pytest


ARM64 = 0x0100000C
X86_64 = 0x01000007
VMADDR = 0x100000000
SNAPSHOT_SYMBOL = "_kDartSnapshotData"


def _command(command: int, contents: bytes) -> bytes:
    size = 8 + len(contents)
    assert size % 4 == 0
    return struct.pack("<II", command, size) + contents


def _segment_and_section() -> bytes:
    # The __TEXT segment deliberately contains the Mach-O header and load commands.
    segment = struct.pack(
        "<II16sQQQQiiII",
        0x19,
        152,
        b"__TEXT\0".ljust(16, b"\0"),
        VMADDR,
        0x1000,
        0,
        0x1000,
        7,
        5,
        1,
        0,
    )
    section = struct.pack(
        "<16s16sQQIIIIIIII",
        b"__text\0".ljust(16, b"\0"),
        b"__TEXT\0".ljust(16, b"\0"),
        VMADDR + 0x400,
        0x100,
        0x400,
        2,
        0,
        0,
        0,
        0,
        0,
        0,
    )
    assert len(segment) == 72
    assert len(section) == 80
    return segment + section


def _thin_macho(*, cpu: int = ARM64, cryptid: int = 0, symtab_override: tuple[int, int, int, int] | None = None,
                command_size_override: int | None = None, note_owner: bytes = b"__dart_app_snap",
                note_offset: int = 0xA00, note_size: int = 8) -> bytes:
    seg = _command(0x19, _segment_and_section()[8:])
    # _segment_and_section includes the command header. Replace it with the helper command wrapper.
    seg = struct.pack("<II", 0x19, 152) + _segment_and_section()[8:]

    symoff, nsyms, stroff, strsize = symtab_override or (0x900, 1, 0x920, 32)
    symtab = _command(0x02, struct.pack("<IIII", symoff, nsyms, stroff, strsize))
    note = _command(0x31, note_owner.ljust(16, b"\0") + struct.pack("<QQ", note_offset, note_size))
    encryption = _command(0x2C, struct.pack("<IIII", 0xA00, 8, cryptid, 0))
    commands = seg + symtab + note + encryption
    command_bytes = command_size_override if command_size_override is not None else len(commands)
    header = struct.pack("<8I", 0xFEEDFACF, cpu, 0, 6, 4, command_bytes, 0, 0)
    contents = bytearray(0x1000)
    contents[:32] = header
    contents[32:32 + min(len(commands), command_bytes)] = commands[:command_bytes]
    name = SNAPSHOT_SYMBOL.encode() + b"\0"
    contents[0x900:0x910] = struct.pack("<IBBHQ", 1, 0x0E, 1, 0, VMADDR + 0x500)
    if symtab_override is None:
        contents[0x920:0x920 + len(name) + 1] = b"\0" + name
    else:
        # Enough stable bytes for malformed-index and unterminated-string fixtures.
        contents[0x920:0x920 + 20] = b"\0_kDartSnapshotData!"
    contents[0xA00:0xA08] = b"NOTEdata"
    return bytes(contents)


def _fat64(arm_slice: bytes) -> bytes:
    arm_offset = 0x1000
    x86_offset = 0x2000
    header_and_records = struct.pack(">II", 0xCAFEBABF, 2)
    header_and_records += struct.pack(">IIQQII", ARM64, 0, arm_offset, len(arm_slice), 12, 0)
    x86_slice = _thin_macho(cpu=X86_64)
    header_and_records += struct.pack(">IIQQII", X86_64, 0, x86_offset, len(x86_slice), 12, 0)
    data = bytearray(x86_offset + len(x86_slice))
    data[:len(header_and_records)] = header_and_records
    data[arm_offset:arm_offset + len(arm_slice)] = arm_slice
    data[x86_offset:x86_offset + len(x86_slice)] = x86_slice
    return bytes(data)


@pytest.fixture(scope="session")
def harness(tmp_path_factory: pytest.TempPathFactory) -> Path:
    compiler = shutil.which("c++") or shutil.which("g++") or shutil.which("clang++")
    if not compiler:
        pytest.skip("C++20 compiler unavailable")
    root = Path(__file__).resolve().parents[1]
    build = tmp_path_factory.mktemp("macho-reader")
    executable = build / "macho_image_reader_harness"
    subprocess.run(
        [compiler, "-std=c++20", "-Wall", "-Wextra", "-Werror", "-I", str(root / "blutter/src"),
         str(root / "blutter/src/MachOImageReader.cpp"), str(root / "tests/macho_image_reader_harness.cpp"),
         "-o", str(executable)],
        check=True,
        capture_output=True,
        text=True,
    )
    return executable


def run_reader(harness: Path, path: Path, operation: str = "info", *args: str) -> subprocess.CompletedProcess[str]:
    return subprocess.run([str(harness), str(path), operation, *args], capture_output=True, text=True)


def test_parse_thin_arm64_symbols_notes_and_vm_mapping(tmp_path: Path, harness: Path) -> None:
    image = tmp_path / "thin-macho"
    image.write_bytes(_thin_macho())
    inspected = run_reader(harness, image)
    assert inspected.returncode == 0, inspected.stderr
    assert "architecture=arm64" in inspected.stdout
    assert "encrypted=0" in inspected.stdout
    assert "segments=1" in inspected.stdout
    assert "sections=1" in inspected.stdout
    assert "notes=1" in inspected.stdout
    assert "slice_offset=0" in inspected.stdout

    mapped = run_reader(harness, image, "symbol-map", SNAPSHOT_SYMBOL)
    assert mapped.returncode == 0, mapped.stderr
    assert f"value={VMADDR + 0x500}" in mapped.stdout
    assert "file_offset=1280" in mapped.stdout


def test_select_arm64_from_fat64(tmp_path: Path, harness: Path) -> None:
    image = tmp_path / "fat64-macho"
    image.write_bytes(_fat64(_thin_macho()))
    inspected = run_reader(harness, image)
    assert inspected.returncode == 0, inspected.stderr
    assert "slice_offset=4096" in inspected.stdout
    assert "architecture=arm64" in inspected.stdout


def test_reject_wrong_architecture(tmp_path: Path, harness: Path) -> None:
    image = tmp_path / "x86-macho"
    image.write_bytes(_thin_macho(cpu=X86_64))
    result = run_reader(harness, image)
    assert result.returncode != 0
    assert "is not arm64" in result.stderr or "is not arm64" in result.stdout


def test_encrypted_macho_is_reported_and_rejected_for_analysis(tmp_path: Path, harness: Path) -> None:
    image = tmp_path / "encrypted-macho"
    image.write_bytes(_thin_macho(cryptid=1))
    inspected = run_reader(harness, image)
    assert inspected.returncode == 0, inspected.stderr
    assert "encrypted=1" in inspected.stdout
    rejected = run_reader(harness, image, "require-clear")
    assert rejected.returncode != 0
    assert "cryptid=1" in rejected.stderr


def test_parse_embedded_macho_from_dart_app_snapshot_note(tmp_path: Path, harness: Path) -> None:
    inner = _thin_macho(cryptid=0)
    note_offset = 0x1000
    outer = bytearray(_thin_macho(note_offset=note_offset, note_size=len(inner)))
    outer.extend(bytes(note_offset + len(inner) - len(outer)))
    outer[note_offset:note_offset + len(inner)] = inner
    image = tmp_path / "outer-app-with-embedded-macho"
    image.write_bytes(outer)
    note = run_reader(harness, image, "note-info", "__dart_app_snap")
    assert note.returncode == 0, note.stderr
    assert f"offset={note_offset}" in note.stdout
    assert f"size={len(inner)}" in note.stdout
    assert f"payload_size={len(inner)}" in note.stdout
    parsed = run_reader(harness, image, "note-macho", "__dart_app_snap")
    assert parsed.returncode == 0, parsed.stderr
    assert f"slice_offset={note_offset}" in parsed.stdout
    assert "architecture=arm64" in parsed.stdout
    assert "encrypted=0" in parsed.stdout


def test_embedded_macho_encryption_is_independently_rejected(tmp_path: Path, harness: Path) -> None:
    inner = _thin_macho(cryptid=1)
    note_offset = 0x1000
    outer = bytearray(_thin_macho(note_offset=note_offset, note_size=len(inner)))
    outer.extend(bytes(note_offset + len(inner) - len(outer)))
    outer[note_offset:note_offset + len(inner)] = inner
    image = tmp_path / "encrypted-embedded-macho"
    image.write_bytes(outer)
    parsed = run_reader(harness, image, "note-macho", "__dart_app_snap")
    assert parsed.returncode == 0, parsed.stderr
    assert "encrypted=1" in parsed.stdout
    rejected = run_reader(harness, image, "note-require-clear", "__dart_app_snap")
    assert rejected.returncode != 0
    assert "cryptid=1" in rejected.stderr


def test_reject_missing_dart_note_owner(tmp_path: Path, harness: Path) -> None:
    image = tmp_path / "different-note-owner"
    image.write_bytes(_thin_macho(note_owner=b"__other_note"))
    result = run_reader(harness, image, "note-macho", "__dart_app_snap")
    assert result.returncode != 0
    assert "the requested LC_NOTE owner was not found" in result.stderr


def test_reject_load_command_table_beyond_file(tmp_path: Path, harness: Path) -> None:
    image = tmp_path / "truncated-commands"
    image.write_bytes(_thin_macho(command_size_override=0x2000))
    result = run_reader(harness, image)
    assert result.returncode != 0
    assert "load commands" in result.stderr


@pytest.mark.parametrize("index", (32, 0xFFFFFFFF))
def test_reject_symbol_string_index_out_of_range(tmp_path: Path, harness: Path, index: int) -> None:
    image = bytearray(_thin_macho())
    struct.pack_into("<I", image, 0x900, index)
    path = tmp_path / f"bad-string-index-{index}"
    path.write_bytes(image)
    result = run_reader(harness, path)
    assert result.returncode != 0
    assert "symbol string index" in result.stderr


def test_reject_unterminated_symbol_name(tmp_path: Path, harness: Path) -> None:
    # String table starts at 0x920 and ends at 0x940. Its first symbol has no NUL terminator.
    image = bytearray(_thin_macho())
    struct.pack_into("<I", image, 0x900, 1)
    image[0x921:0x940] = b"A" * (0x940 - 0x921)
    path = tmp_path / "unterminated-symbol-name"
    path.write_bytes(image)
    result = run_reader(harness, path)
    assert result.returncode != 0
    assert "is not NUL terminated" in result.stderr


def test_reject_conflicting_duplicate_symbols(tmp_path: Path, harness: Path) -> None:
    image = bytearray(_thin_macho())
    # Expand the symtab to two records and make the second same-name symbol disagree.
    commands = image[32:]
    # Locate LC_SYMTAB and update its nsyms from 1 to 2.
    offset = 32
    while offset + 8 <= 32 + struct.unpack_from("<I", image, 20)[0]:
        cmd, cmdsize = struct.unpack_from("<II", image, offset)
        if cmd == 0x02:
            struct.pack_into("<I", image, offset + 12, 2)
            break
        offset += cmdsize
    struct.pack_into("<IBBHQ", image, 0x910, 1, 0x0E, 1, 0, VMADDR + 0x600)
    path = tmp_path / "duplicate-symbol"
    path.write_bytes(image)
    result = run_reader(harness, path)
    assert result.returncode != 0
    assert "conflicting definitions" in result.stderr
