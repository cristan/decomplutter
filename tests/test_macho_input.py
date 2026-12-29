from pathlib import Path
import struct
import zipfile

import pytest

from extract_dart_info import extract_dart_info, extract_libflutter_info, extract_snapshot_hash_flags
from macho_input import (
    extract_bundle,
    extract_ipa,
    find_dart_snapshot_note,
    inspect_binary,
    inspect_macho_image,
    macho_symbol_file_offset,
    find_dart_snapshot_source,
)


ARM64 = 0x0100000C
X86_64 = 0x01000007


def thin_header(cpu: int = ARM64, endian: str = "<") -> bytes:
    return struct.pack(endian + "8I", 0xFEEDFACF, cpu, 0, 6, 0, 0, 0, 0)


def macho_with_note(payload: bytes, owner: str = "__dart_app_snap", cryptid: int = 0) -> bytes:
    commands = [struct.pack("<II16sQQ", 0x31, 40, owner.encode().ljust(16, b"\0"), 128, len(payload))]
    if cryptid:
        commands.append(struct.pack("<6I", 0x2C, 24, 128, len(payload), cryptid, 0))
    command_data = b"".join(commands)
    header = struct.pack("<8I", 0xFEEDFACF, ARM64, 0, 6, len(commands), len(command_data), 0, 0)
    return (header + command_data).ljust(128, b"\0") + payload


def macho_snapshot_payload() -> bytes:
    data_name = b"_kDartSnapshotData"
    text_name = b"_kDartSnapshotText"
    symbol_names = b"\0" + data_name + b"\0" + text_name + b"\0"
    symoff = 128
    stroff = symoff + 32
    size = 512
    segment = struct.pack(
        "<II16sQQQQIIII", 0x19, 72, b"__TEXT".ljust(16, b"\0"),
        0x100000000, 0x1000, 0, size, 7, 5, 0, 0
    )
    symtab = struct.pack("<6I", 0x2, 24, symoff, 2, stroff, len(symbol_names))
    header = struct.pack("<8I", 0xFEEDFACF, ARM64, 0, 6, 2, 96, 0, 0)
    payload = bytearray(size)
    payload[:32] = header
    payload[32:104] = segment
    payload[104:128] = symtab
    payload[symoff : symoff + 16] = struct.pack("<IBBHQ", 1, 0x0F, 1, 0, 0x100000100)
    second_name = 1 + len(data_name) + 1
    payload[symoff + 16 : symoff + 32] = struct.pack("<IBBHQ", second_name, 0x0F, 1, 0, 0x100000180)
    payload[stroff : stroff + len(symbol_names)] = symbol_names
    payload[0x100 + 20 : 0x100 + 52] = b"0123456789abcdef0123456789abcdef"
    payload[0x100 + 52 : 0x100 + 84] = b"compressed-pointers null-safety\0"
    return bytes(payload)


def macho_dual_snapshot_payload() -> bytes:
    data_names = (
        b"_kDartVmSnapshotData",
        b"_kDartVmSnapshotInstructions",
        b"_kDartIsolateSnapshotData",
        b"_kDartIsolateSnapshotInstructions",
    )
    strings = b"\0" + b"\0".join(data_names) + b"\0"
    symoff = 128
    stroff = symoff + len(data_names) * 16
    segment = struct.pack(
        "<II16sQQQQIIII", 0x19, 72, b"__TEXT".ljust(16, b"\0"),
        0x100000000, 0x2000, 0, 1024, 7, 5, 0, 0,
    )
    symtab = struct.pack("<6I", 0x2, 24, symoff, len(data_names), stroff, len(strings))
    header = struct.pack("<8I", 0xFEEDFACF, ARM64, 0, 6, 2, 96, 0, 0)
    image = bytearray(1024)
    image[:32] = header
    image[32:104] = segment
    image[104:128] = symtab
    string_offsets = []
    cursor = 1
    for name in data_names:
        string_offsets.append(cursor)
        cursor += len(name) + 1
    for index, (name, offset) in enumerate(zip(data_names, (0x200, 0x280, 0x300, 0x380))):
        image[symoff + index * 16 : symoff + (index + 1) * 16] = struct.pack(
            "<IBBHQ", string_offsets[index], 0x0F, 1, 0, 0x100000000 + offset,
        )
    image[stroff : stroff + len(strings)] = strings
    image[0x200 + 20 : 0x200 + 52] = b"0123456789abcdef0123456789abcdef"
    image[0x200 + 52 : 0x200 + 84] = b"compressed-pointers null-safety\0"
    return bytes(image)


def fat_file(endian: str = ">", *, wide_offsets: bool = False) -> bytes:
    magic = 0xCAFEBABF if wide_offsets else 0xCAFEBABE
    layout = endian + ("IIQQII" if wide_offsets else "IIIII")
    header = struct.pack(endian + "2I", magic, 2)
    for cpu, offset in ((ARM64, 128), (X86_64, 160)):
        record = (cpu, 0, offset, 32, 5, 0) if wide_offsets else (cpu, 0, offset, 32, 5)
        header += struct.pack(layout, *record)
    return header.ljust(128, b"\0") + thin_header(ARM64) + thin_header(X86_64)


@pytest.mark.parametrize("endian", ("<", ">"))
def test_inspect_thin_macho(tmp_path: Path, endian: str) -> None:
    thin = tmp_path / "App"
    thin.write_bytes(thin_header(endian=endian))
    assert inspect_binary(thin).format == "macho64"
    assert inspect_binary(thin).architectures == ("arm64",)
    assert inspect_binary(thin).has_arm64


def test_inspect_macho_image_and_snapshot_note(tmp_path: Path) -> None:
    app = tmp_path / "App"
    payload = b"snapshot payload"
    app.write_bytes(macho_with_note(payload))
    info = inspect_macho_image(app)
    assert info.architecture == "arm64"
    assert not info.encrypted
    parsed_info, note = find_dart_snapshot_note(app)
    assert parsed_info == info
    assert (note.owner, note.offset, note.size) == ("__dart_app_snap", 128, len(payload))


def test_inspect_macho_image_reports_encrypted_cryptid(tmp_path: Path) -> None:
    app = tmp_path / "encrypted-App"
    app.write_bytes(macho_with_note(b"payload", cryptid=1))
    info = inspect_macho_image(app)
    assert info.encrypted
    assert info.encryption_cryptid == 1
    with pytest.raises(ValueError, match="cryptid=1"):
        find_dart_snapshot_note(app)


def test_macho_snapshot_symbol_maps_to_file_offset() -> None:
    payload = macho_snapshot_payload()
    offset, symbol = macho_symbol_file_offset(payload, ("_kDartSnapshotData",))
    assert (offset, symbol) == (0x100, "_kDartSnapshotData")


def test_extract_ios_snapshot_hash_and_engine_version(tmp_path: Path) -> None:
    app = tmp_path / "App"
    flutter = tmp_path / "Flutter"
    nested = macho_snapshot_payload()
    app.write_bytes(macho_with_note(nested))
    engine_a = b"a" * 40
    engine_b = b"b" * 40
    flutter.write_bytes(macho_with_note(b"", owner="unused") + b"\0" + engine_a + b"\0" + engine_b + b"\0 3.14.0 (stable)\0")

    assert extract_snapshot_hash_flags(str(app)) == (
        "0123456789abcdef0123456789abcdef",
        ["compressed-pointers", "null-safety"],
    )
    engine_ids, engine_version, arch, os_name = extract_libflutter_info(str(flutter))
    version, snapshot_hash, flags, arch, os_name = extract_dart_info(str(app), str(flutter))
    assert engine_ids == [engine_a.decode(), engine_b.decode()]
    assert (version, engine_version, snapshot_hash, flags, arch, os_name) == (
        "3.14.0", "3.14.0", "0123456789abcdef0123456789abcdef",
        ["compressed-pointers", "null-safety"], "arm64", "ios",
    )


def test_extract_ios_direct_single_snapshot_symbols(tmp_path: Path) -> None:
    app = tmp_path / "App"
    flutter = tmp_path / "Flutter"
    app.write_bytes(macho_snapshot_payload())
    flutter.write_bytes(
        thin_header()
        + b"\0"
        + b"1" * 40
        + b"\0 3.14.0 (stable)\0"
    )

    source = find_dart_snapshot_source(app)
    assert source.kind == "direct-single"
    assert dict(source.symbols)["snapshot-data"] == 0x100
    info = extract_dart_info(str(app), str(flutter))
    assert info[0] == "3.14.0"
    assert info[1] == "0123456789abcdef0123456789abcdef"
    assert info[3:] == ("arm64", "ios")


def test_extract_ios_direct_dual_snapshot_symbols(tmp_path: Path) -> None:
    app = tmp_path / "App"
    flutter = tmp_path / "Flutter"
    app.write_bytes(macho_dual_snapshot_payload())
    flutter.write_bytes(thin_header() + b"\0" + b"1" * 40 + b"\0 3.10.8 (stable)\0")

    source = find_dart_snapshot_source(app)
    assert source.kind == "direct-dual"
    assert set(dict(source.symbols)) == {
        "vm-snapshot-data", "vm-snapshot-text", "isolate-snapshot-data", "isolate-snapshot-text"
    }
    info = extract_dart_info(str(app), str(flutter))
    assert info[0] == "3.10.8"
    assert info[1] == "0123456789abcdef0123456789abcdef"
    assert info[3:] == ("arm64", "ios")


@pytest.mark.parametrize("endian", ("<", ">"))
@pytest.mark.parametrize("wide_offsets", (False, True))
def test_inspect_fat_macho(tmp_path: Path, endian: str, wide_offsets: bool) -> None:
    fat = tmp_path / "Flutter"
    fat.write_bytes(fat_file(endian, wide_offsets=wide_offsets))
    assert inspect_binary(fat).format == "macho-fat"
    assert inspect_binary(fat).architectures == ("arm64", "x86_64")


@pytest.mark.parametrize(
    ("contents", "error"),
    (
        (thin_header()[:8], "header is incomplete"),
        (fat_file()[:4], "FAT header is incomplete"),
        (fat_file()[:28], "architecture table"),
        (fat_file()[:-1], "out of range"),
        (fat_file()[:128] + thin_header(X86_64) + fat_file()[160:], "CPU type"),
    ),
)
def test_reject_incomplete_macho_metadata(tmp_path: Path, contents: bytes, error: str) -> None:
    binary = tmp_path / "invalid"
    binary.write_bytes(contents)
    with pytest.raises(ValueError, match=error):
        inspect_binary(binary)


def test_reject_overlapping_fat_slices(tmp_path: Path) -> None:
    binary = tmp_path / "overlap"
    contents = fat_file()
    binary.write_bytes(contents[:28] + contents[8:28] + contents[48:])
    with pytest.raises(ValueError, match="slice ranges overlap"):
        inspect_binary(binary)


@pytest.mark.parametrize(("offset", "error"), ((16, "overlaps the architecture table"), (129, "not aligned")))
def test_reject_invalid_fat_offset(tmp_path: Path, offset: int, error: str) -> None:
    binary = tmp_path / "offset"
    contents = bytearray(fat_file())
    struct.pack_into(">I", contents, 16, offset)
    binary.write_bytes(contents)
    with pytest.raises(ValueError, match=error):
        inspect_binary(binary)


@pytest.mark.parametrize("prefix", ("", "./"))
def test_extract_standard_flutter_ipa(tmp_path: Path, prefix: str) -> None:
    ipa = tmp_path / "sample.ipa"
    app_name = prefix + "Payload/Runner.app/Frameworks/App.framework/App"
    flutter_name = prefix + "Payload/Runner.app/Frameworks/Flutter.framework/Flutter"
    with zipfile.ZipFile(ipa, "w") as archive:
        archive.writestr(app_name, thin_header())
        archive.writestr(flutter_name, thin_header())
        archive.writestr(
            "Payload/Runner.app/Watch/Companion.app/Frameworks/App.framework/App",
            thin_header(),
        )

    output = tmp_path / "extracted"
    binaries = extract_ipa(ipa, output)
    assert binaries.source_entries == (app_name, flutter_name)
    assert binaries.app.read_bytes().startswith(b"\xcf\xfa\xed\xfe")
    assert binaries.flutter.read_bytes().startswith(b"\xcf\xfa\xed\xfe")


def write_framework_pair(bundle: Path) -> None:
    app = bundle / "Frameworks" / "App.framework" / "App"
    flutter = bundle / "Frameworks" / "Flutter.framework" / "Flutter"
    app.parent.mkdir(parents=True)
    flutter.parent.mkdir(parents=True)
    app.write_bytes(thin_header())
    flutter.write_bytes(thin_header())


@pytest.mark.parametrize("relative_root", (".", "Payload", "Payload/Runner.app"))
def test_extract_unpacked_payload(tmp_path: Path, relative_root: str) -> None:
    bundle = tmp_path / "Payload" / "Runner.app"
    write_framework_pair(bundle)
    write_framework_pair(bundle / "Watch" / "Companion.app")

    binaries = extract_bundle(tmp_path / relative_root, tmp_path / "out")
    assert all(str(bundle / "Frameworks") in path for path in binaries.source_entries)
    assert binaries.app.name == "App"
    assert binaries.flutter.name == "Flutter"


def test_extract_ipa_reports_missing_flutter_framework(tmp_path: Path) -> None:
    ipa = tmp_path / "missing.ipa"
    with zipfile.ZipFile(ipa, "w") as archive:
        archive.writestr("Payload/Runner.app/Info.plist", b"plist")

    with pytest.raises(ValueError, match="has no"):
        extract_ipa(ipa, tmp_path / "out")


def test_extract_ipa_rejects_frameworks_from_different_bundles(tmp_path: Path) -> None:
    ipa = tmp_path / "mixed.ipa"
    with zipfile.ZipFile(ipa, "w") as archive:
        archive.writestr("Payload/First.app/Frameworks/App.framework/App", thin_header())
        archive.writestr("Payload/Second.app/Frameworks/Flutter.framework/Flutter", thin_header())

    output = tmp_path / "out"
    with pytest.raises(ValueError, match="no App.framework/App"):
        extract_ipa(ipa, output)
    assert not output.exists()


def test_extract_ipa_rejects_multiple_complete_bundles(tmp_path: Path) -> None:
    ipa = tmp_path / "ambiguous.ipa"
    with zipfile.ZipFile(ipa, "w") as archive:
        for bundle in ("First.app", "Second.app"):
            for framework in ("App", "Flutter"):
                archive.writestr(
                    f"Payload/{bundle}/Frameworks/{framework}.framework/{framework}", thin_header()
                )

    with pytest.raises(ValueError, match="multiple"):
        extract_ipa(ipa, tmp_path / "out")


@pytest.mark.parametrize("prefix", ("", "./"))
def test_extract_ipa_rejects_duplicate_framework_member(tmp_path: Path, prefix: str) -> None:
    ipa = tmp_path / "duplicate.ipa"
    app = "Payload/Runner.app/Frameworks/App.framework/App"
    with zipfile.ZipFile(ipa, "w") as archive:
        archive.writestr(app, thin_header())
        if prefix:
            archive.writestr(prefix + app, thin_header())
        else:
            with pytest.warns(UserWarning, match="Duplicate name"):
                archive.writestr(app, thin_header())
        archive.writestr("Payload/Runner.app/Frameworks/Flutter.framework/Flutter", thin_header())

    with pytest.raises(ValueError, match="duplicate"):
        extract_ipa(ipa, tmp_path / "out")


def test_extract_bundle_requires_explicit_choice_for_multiple_apps(tmp_path: Path) -> None:
    payload = tmp_path / "Payload"
    for name in ("First.app", "Second.app"):
        write_framework_pair(payload / name)

    with pytest.raises(ValueError, match="specify"):
        extract_bundle(payload, tmp_path / "out")
    selected = payload / "Second.app"
    assert all(str(selected) in path for path in extract_bundle(selected, tmp_path / "out").source_entries)


def test_extract_bundle_rejects_framework_link_outside_bundle(tmp_path: Path) -> None:
    bundle = tmp_path / "Runner.app"
    write_framework_pair(bundle)
    unrelated = tmp_path / "Flutter"
    unrelated.write_bytes(thin_header())
    flutter = bundle / "Frameworks" / "Flutter.framework" / "Flutter"
    flutter.unlink()
    flutter.symlink_to(unrelated)

    with pytest.raises(ValueError, match="outside the .app directory"):
        extract_bundle(bundle, tmp_path / "out")


def test_extract_bundle_accepts_framework_link_within_bundle(tmp_path: Path) -> None:
    bundle = tmp_path / "Runner.app"
    write_framework_pair(bundle)
    flutter = bundle / "Frameworks" / "Flutter.framework" / "Flutter"
    actual = flutter.with_name("FlutterBinary")
    flutter.rename(actual)
    flutter.symlink_to(actual.name)

    assert extract_bundle(bundle, tmp_path / "out").flutter.read_bytes() == thin_header()
