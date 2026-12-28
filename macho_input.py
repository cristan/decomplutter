"""Dependency-free helpers for locating and validating Flutter iOS AOT inputs.

This module checks IPA/Payload/App bundle pairing, arm64 Mach-O slices,
encryption markers and version-specific Dart snapshot symbols or LC_NOTE
containers before the native analysis core maps the same input.
"""
from __future__ import annotations

from dataclasses import dataclass
from pathlib import Path
import re
import shutil
import struct
from typing import BinaryIO
import zipfile


MACHO32_LE = b"\xce\xfa\xed\xfe"
MACHO32_BE = b"\xfe\xed\xfa\xce"
MACHO64_LE = b"\xcf\xfa\xed\xfe"
MACHO64_BE = b"\xfe\xed\xfa\xcf"
FAT_BE = b"\xca\xfe\xba\xbe"
FAT_LE = b"\xbe\xba\xfe\xca"
FAT64_BE = b"\xca\xfe\xba\xbf"
FAT64_LE = b"\xbf\xba\xfe\xca"
CPU_TYPE_ARM64 = 0x0100000C
CPU_TYPE_X86_64 = 0x01000007
CPU_TYPE_ARM = 12
CPU_TYPE_I386 = 7
THIN_HEADERS = {
    MACHO32_LE: ("<", 28, "macho32"),
    MACHO32_BE: (">", 28, "macho32"),
    MACHO64_LE: ("<", 32, "macho64"),
    MACHO64_BE: (">", 32, "macho64"),
}
FAT_RECORDS = {
    FAT_BE: struct.Struct(">IIIII"),
    FAT_LE: struct.Struct("<IIIII"),
    FAT64_BE: struct.Struct(">IIQQII"),
    FAT64_LE: struct.Struct("<IIQQII"),
}
LC_SYMTAB = 0x2
LC_SEGMENT_64 = 0x19
LC_ENCRYPTION_INFO = 0x21
LC_ENCRYPTION_INFO_64 = 0x2C
LC_NOTE = 0x31
MACHO_NOTE = struct.Struct("<II16sQQ")
IPA_FRAMEWORK = re.compile(
    r"Payload/([^/]+\.app)/Frameworks/(App|Flutter)\.framework/\2"
)


@dataclass(frozen=True)
class MachOInfo:
    """Format and architecture information for one native binary."""

    format: str
    architectures: tuple[str, ...]

    @property
    def is_macho(self) -> bool:
        return self.format.startswith("macho")

    @property
    def has_arm64(self) -> bool:
        return "arm64" in self.architectures


@dataclass(frozen=True)
class IosFlutterBinaries:
    """The two standard Flutter iOS framework binaries and their source paths."""

    app: Path
    flutter: Path
    source_entries: tuple[str, ...]


@dataclass(frozen=True)
class MachONote:
    owner: str
    offset: int
    size: int


@dataclass(frozen=True)
class MachOSegment:
    name: str
    vmaddr: int
    vmsize: int
    fileoff: int
    filesize: int


@dataclass(frozen=True)
class MachOImageInfo:
    """Checked load-command metadata for the selected thin Mach-O slice."""

    format: str
    architecture: str
    slice_offset: int
    slice_size: int
    encrypted: bool
    encryption_cryptid: int
    notes: tuple[MachONote, ...]
    segments: tuple[MachOSegment, ...]
    symtab: tuple[int, int, int, int] | None


@dataclass(frozen=True)
class MachOSnapshotSource:
    """How the App.framework Mach-O exposes its embedded Dart AOT snapshot."""

    kind: str
    image: MachOImageInfo
    note: MachONote | None
    symbols: tuple[tuple[str, int], ...]


def _thin_slice(data: bytes, base: int, size: int) -> MachOImageInfo:
    """Parse one little-endian 64-bit Mach-O image with strict range checks."""

    if size < 32 or base < 0 or base + size > len(data):
        raise ValueError("Mach-O arm64 slice header is incomplete or out of range")
    magic = data[base : base + 4]
    if magic != MACHO64_LE:
        raise ValueError("iOS arm64 requires a little-endian 64-bit Mach-O slice")
    cpu_type, _, _, command_count, command_bytes, _, _ = struct.unpack_from(
        "<7I", data, base + 4
    )
    if cpu_type != CPU_TYPE_ARM64:
        raise ValueError(f"Mach-O slice CPU type is not arm64：{_architecture(cpu_type)}")
    command_start = base + 32
    command_end = command_start + command_bytes
    slice_end = base + size
    if command_end < command_start or command_end > slice_end:
        raise ValueError("Mach-O load-command area exceeds the arm64 slice")

    cursor = command_start
    notes: list[MachONote] = []
    segments: list[MachOSegment] = []
    symtab: tuple[int, int, int, int] | None = None
    cryptid: int | None = None
    for index in range(command_count):
        if cursor + 8 > command_end:
            raise ValueError(f"Mach-O load command {index + 1} header is incomplete")
        command, command_size = struct.unpack_from("<II", data, cursor)
        if command_size < 8 or cursor + command_size > command_end:
            raise ValueError(f"Mach-O load command {index + 1} has an invalid length or exceeds the range")
        if command == LC_NOTE:
            if command_size < MACHO_NOTE.size:
                raise ValueError("Mach-O LC_NOTE command is incomplete")
            _, _, raw_owner, note_offset, note_size = MACHO_NOTE.unpack_from(data, cursor)
            try:
                owner = raw_owner.split(b"\0", 1)[0].decode("ascii")
            except UnicodeDecodeError as error:
                raise ValueError("Mach-O LC_NOTE owner is not ASCII") from error
            if note_size and (note_offset > size or note_size > size - note_offset):
                raise ValueError(f"Mach-O LC_NOTE {owner!r} data exceeds the arm64 slice")
            notes.append(MachONote(owner, note_offset, note_size))
        elif command == LC_SEGMENT_64:
            if command_size < 72:
                raise ValueError("Mach-O LC_SEGMENT_64 command is incomplete")
            raw_name = data[cursor + 8 : cursor + 24]
            try:
                name = raw_name.split(b"\0", 1)[0].decode("ascii")
            except UnicodeDecodeError as error:
                raise ValueError("Mach-O segment name is not ASCII") from error
            vmaddr, vmsize, fileoff, filesize = struct.unpack_from("<QQQQ", data, cursor + 24)
            section_count = struct.unpack_from("<I", data, cursor + 64)[0]
            if 72 + section_count * 80 > command_size:
                raise ValueError(f"Mach-O segment {name!r} section table exceeds the command range")
            if fileoff > size or filesize > size - fileoff:
                raise ValueError(f"Mach-O segment {name!r} file range exceeds the arm64 slice")
            segments.append(MachOSegment(name, vmaddr, vmsize, fileoff, filesize))
        elif command == LC_SYMTAB:
            if command_size < 24:
                raise ValueError("Mach-O LC_SYMTAB command is incomplete")
            values = struct.unpack_from("<4I", data, cursor + 8)
            candidate = (values[0], values[1], values[2], values[3])
            symbol_offset, symbol_count, string_offset, string_size = candidate
            if symbol_offset > size or symbol_count > (size - symbol_offset) // 16:
                raise ValueError("Mach-O symbol table exceeds the arm64 slice")
            if string_offset > size or string_size > size - string_offset:
                raise ValueError("Mach-O string table exceeds the arm64 slice")
            if symtab is not None and symtab != candidate:
                raise ValueError("Mach-O contains conflicting LC_SYMTAB commands")
            symtab = candidate
        elif command == LC_ENCRYPTION_INFO_64:
            if command_size < 24:
                raise ValueError("Mach-O LC_ENCRYPTION_INFO_64 command is incomplete")
            _, _, crypt_offset, crypt_size, value, _ = struct.unpack_from("<6I", data, cursor)
            if crypt_size and (crypt_offset > size or crypt_size > size - crypt_offset):
                raise ValueError("Mach-O encryption range exceeds the arm64 slice")
            if cryptid is not None and cryptid != value:
                raise ValueError("Mach-O contains conflicting encryption markers")
            cryptid = value
        elif command == LC_ENCRYPTION_INFO:
            if command_size < 20:
                raise ValueError("Mach-O LC_ENCRYPTION_INFO command is incomplete")
            _, _, crypt_offset, crypt_size, value = struct.unpack_from("<5I", data, cursor)
            if crypt_size and (crypt_offset > size or crypt_size > size - crypt_offset):
                raise ValueError("Mach-O encryption range exceeds the arm64 slice")
            if cryptid is not None and cryptid != value:
                raise ValueError("Mach-O contains conflicting encryption markers")
            cryptid = value
        cursor += command_size

    if cursor != command_end:
        raise ValueError("Mach-O load-command size does not match the header")
    return MachOImageInfo(
        "macho64",
        "arm64",
        base,
        size,
        cryptid not in (None, 0),
        0 if cryptid is None else cryptid,
        tuple(notes),
        tuple(segments),
        symtab,
    )


def inspect_macho_image(path: Path, architecture: str = "arm64") -> MachOImageInfo:
    """Return checked Mach-O metadata for one requested architecture slice."""

    if architecture != "arm64":
        raise ValueError(f"Flutter iOS snapshot analysis supports only arm64, received {architecture}")
    data = path.read_bytes()
    if data[:4] in THIN_HEADERS:
        return _thin_slice(data, 0, len(data))
    if data[:4] not in FAT_RECORDS:
        raise ValueError(f"file is not a supported Mach-O：{path}")
    magic = data[:4]
    layout = FAT_RECORDS[magic]
    endian = "big" if magic in (FAT_BE, FAT64_BE) else "little"
    if len(data) < 8:
        raise ValueError("Mach-O FAT header is incomplete")
    count = int.from_bytes(data[4:8], endian)
    table_end = 8 + count * layout.size
    if count == 0 or count > 128 or table_end > len(data):
        raise ValueError("Mach-O FAT architecture table is empty, too large, or out of range")
    arm64_record: tuple[int, int] | None = None
    ranges: list[tuple[int, int]] = []
    for index in range(count):
        record = layout.unpack_from(data, 8 + index * layout.size)
        cpu_type, _, offset, slice_size = record[:4]
        alignment = record[4]
        if not slice_size or offset < table_end or offset > len(data) or slice_size > len(data) - offset:
            raise ValueError(f"Mach-O FAT slice {index + 1} is out of range or overlaps the architecture table")
        if alignment >= offset.bit_length() or offset % (1 << alignment):
            raise ValueError(f"Mach-O FAT slice {index + 1} offset is not aligned")
        ranges.append((offset, offset + slice_size))
        if cpu_type == CPU_TYPE_ARM64:
            if arm64_record is not None:
                raise ValueError("Mach-O FAT contains multiple arm64 slices and the input is ambiguous")
            arm64_record = (offset, slice_size)
    ranges.sort()
    for (_, previous_end), (current_start, _) in zip(ranges, ranges[1:]):
        if current_start < previous_end:
            raise ValueError("Mach-O FAT slice ranges overlap")
    if arm64_record is None:
        raise ValueError("Mach-O FAT file has no arm64 slice")
    return _thin_slice(data, *arm64_record)


def find_dart_snapshot_source(path: Path) -> MachOSnapshotSource:
    """Find the unique Dart snapshot note or direct symbols in an iOS App binary."""

    info = inspect_macho_image(path)
    if info.encrypted:
        raise ValueError(
            f"App.framework/App arm64 slice has encryption marker cryptid={info.encryption_cryptid}; analysis is rejected"
        )
    notes = [note for note in info.notes if note.owner == "__dart_app_snap"]
    if len(notes) > 1:
        raise ValueError(
            "App.framework/App must contain exactly one __dart_app_snap LC_NOTE,"
            f"found {len(notes)} note(s)"
        )
    if notes:
        note = notes[0]
        if note.size == 0:
            raise ValueError("__dart_app_snap LC_NOTE payload has zero length")
        return MachOSnapshotSource("lc-note", info, note, ())

    data = path.read_bytes()[info.slice_offset : info.slice_offset + info.slice_size]
    layouts = (
        (
            "direct-single",
            (
                ("snapshot-data", ("_kDartSnapshotData", "__kDartSnapshotData")),
                ("snapshot-text", ("_kDartSnapshotText", "__kDartSnapshotText")),
            ),
        ),
        (
            "direct-dual",
            (
                ("vm-snapshot-data", ("_kDartVmSnapshotData", "__kDartVmSnapshotData")),
                ("vm-snapshot-text", ("_kDartVmSnapshotInstructions", "__kDartVmSnapshotInstructions")),
                ("isolate-snapshot-data", ("_kDartIsolateSnapshotData", "__kDartIsolateSnapshotData")),
                ("isolate-snapshot-text", ("_kDartIsolateSnapshotInstructions", "__kDartIsolateSnapshotInstructions")),
            ),
        ),
    )
    matches: list[tuple[str, tuple[tuple[str, int], ...]]] = []
    partial: list[str] = []
    for layout_name, symbol_groups in layouts:
        resolved: list[tuple[str, int]] = []
        missing: list[str] = []
        for role, candidates in symbol_groups:
            try:
                offset, _ = macho_symbol_file_offset(data, candidates)
            except ValueError:
                missing.append(role)
            else:
                resolved.append((role, info.slice_offset + offset))
        if not missing:
            matches.append((layout_name, tuple(resolved)))
        elif resolved:
            partial.append(f"{layout_name} missing {', '.join(missing)}")
    if len(matches) > 1:
        raise ValueError("App.framework/App contains both single-snapshot and dual-snapshot direct symbols, layout is ambiguous")
    if matches:
        kind, symbols = matches[0]
        return MachOSnapshotSource(kind, info, None, symbols)
    if partial:
        raise ValueError("App.framework/App  direct snapshot symbols are incomplete:" + "; ".join(partial))
    raise ValueError("App.framework/App has neither __dart_app_snap LC_NOTE nor known direct snapshot symbols")


def find_dart_snapshot_note(path: Path) -> tuple[MachOImageInfo, MachONote]:
    """Compatibility helper for consumers that require the LC_NOTE layout."""

    source = find_dart_snapshot_source(path)
    if source.kind != "lc-note" or source.note is None:
        raise ValueError(f"App.framework/App uses {source.kind} snapshot symbols instead of LC_NOTE")
    return source.image, source.note


def macho_symbol_file_offset(data: bytes, symbol_names: tuple[str, ...]) -> tuple[int, str]:
    """Resolve one defined Mach-O symbol to a file offset in a thin image."""

    image = _thin_slice(data, 0, len(data))
    if image.symtab is None:
        raise ValueError("embedded Mach-O snapshot has no LC_SYMTAB")
    symbol_offset, symbol_count, string_offset, string_size = image.symtab
    table = memoryview(data)[symbol_offset : symbol_offset + symbol_count * 16]
    strings = memoryview(data)[string_offset : string_offset + string_size]
    requested = set(symbol_names)
    matches: list[tuple[str, int, int]] = []
    for index in range(symbol_count):
        strx, symbol_type, section_index, _, value = struct.unpack_from("<IBBHQ", table, index * 16)
        if strx >= string_size:
            raise ValueError(f"Mach-O symbol {index}  string index is out of range")
        end = bytes(strings[strx:]).find(b"\0")
        if end < 0:
            raise ValueError(f"Mach-O symbol {index}  name is not NUL terminated")
        try:
            name = bytes(strings[strx : strx + end]).decode("utf-8")
        except UnicodeDecodeError as error:
            raise ValueError(f"Mach-O symbol {index}  name is not UTF-8") from error
        # N_UNDF symbols do not carry a location in this image.
        if name not in requested or (symbol_type & 0x0E) == 0:
            continue
        matches.append((name, value, section_index))

    if not matches:
        raise ValueError(f"embedded Mach-O snapshot is missing symbols:{' / '.join(symbol_names)}")
    values = {(value, section) for _, value, section in matches}
    if len(values) != 1:
        raise ValueError("target snapshot symbol addresses conflict in embedded Mach-O snapshot")
    value, _ = next(iter(values))
    for segment in image.segments:
        if segment.vmaddr <= value < segment.vmaddr + segment.filesize:
            offset = segment.fileoff + value - segment.vmaddr
            if offset >= len(data):
                break
            return offset, matches[0][0]
    raise ValueError("Mach-O snapshot symbol is not in a file-mapped segment")


def _architecture(cpu_type: int) -> str:
    return {
        CPU_TYPE_ARM64: "arm64",
        CPU_TYPE_X86_64: "x86_64",
        CPU_TYPE_ARM: "arm",
        CPU_TYPE_I386: "i386",
    }.get(cpu_type, f"cpu_{cpu_type:#x}")


def _read_thin_header(stream: BinaryIO, magic: bytes, size: int) -> tuple[str, int]:
    endian, header_size, binary_format = THIN_HEADERS[magic]
    if size < header_size:
        raise ValueError("Mach-O header is incomplete")
    header = stream.read(header_size - len(magic))
    if len(header) != header_size - len(magic):
        raise ValueError("Mach-O header is incomplete")
    return binary_format, struct.unpack_from(endian + "I", header)[0]


def _inspect_fat(stream: BinaryIO, magic: bytes, file_size: int) -> MachOInfo:
    layout = FAT_RECORDS[magic]
    count_bytes = stream.read(4)
    if len(count_bytes) != 4:
        raise ValueError("Mach-O FAT header is incomplete")
    count = int.from_bytes(count_bytes, "big" if magic in (FAT_BE, FAT64_BE) else "little")
    table_end = 8 + count * layout.size
    if not count or table_end > file_size:
        raise ValueError("Mach-O FAT architecture table is empty or out of range")

    architectures: dict[str, None] = {}
    ranges: list[tuple[int, int]] = []
    for index in range(count):
        record = stream.read(layout.size)
        if len(record) != layout.size:
            raise ValueError("Mach-O FAT architecture table is incomplete")
        cpu_type, _, offset, size, alignment = layout.unpack(record)[:5]
        end = offset + size
        if not size or offset < table_end or end > file_size:
            raise ValueError(f"Mach-O FAT slice {index + 1} is out of range or overlaps the architecture table")
        if alignment >= offset.bit_length() or offset % (1 << alignment):
            raise ValueError(f"Mach-O FAT slice {index + 1} offset is not aligned")
        ranges.append((offset, end))

        next_record = stream.tell()
        stream.seek(offset)
        slice_magic = stream.read(min(4, size))
        if slice_magic not in THIN_HEADERS:
            raise ValueError(f"Mach-O FAT slice {index + 1} does not contain a Mach-O header")
        _, slice_cpu = _read_thin_header(stream, slice_magic, size)
        if slice_cpu != cpu_type:
            raise ValueError(f"Mach-O FAT slice {index + 1}  CPU type does not match the architecture table")
        architectures[_architecture(cpu_type)] = None
        stream.seek(next_record)

    ranges.sort()
    for (_, previous_end), (current_start, _) in zip(ranges, ranges[1:]):
        if current_start < previous_end:
            raise ValueError("Mach-O FAT slice ranges overlap")
    return MachOInfo("macho-fat", tuple(architectures))


def inspect_binary(path: Path) -> MachOInfo:
    """Identify ELF or Mach-O metadata, rejecting incomplete Mach-O headers."""

    with path.open("rb") as stream:
        magic = stream.read(4)
        if magic == b"\x7fELF":
            return MachOInfo("elf", ())
        if magic in THIN_HEADERS or magic in FAT_RECORDS:
            file_size = stream.seek(0, 2)
            stream.seek(4)
            if magic in THIN_HEADERS:
                binary_format, cpu_type = _read_thin_header(stream, magic, file_size)
                return MachOInfo(binary_format, (_architecture(cpu_type),))
            return _inspect_fat(stream, magic, file_size)
    return MachOInfo("unknown", ())


def _framework_members(archive: zipfile.ZipFile) -> tuple[zipfile.ZipInfo, zipfile.ZipInfo]:
    bundles: dict[str, dict[str, zipfile.ZipInfo]] = {}
    for member in archive.infolist():
        name = member.filename
        while name.startswith("./"):
            name = name[2:]
        match = IPA_FRAMEWORK.fullmatch(name)
        if match is None:
            continue
        bundle, framework = match.groups()
        members = bundles.setdefault(bundle, {})
        if framework in members:
            raise ValueError(f"duplicate framework member in IPA:{name}")
        members[framework] = member

    complete = [members for members in bundles.values() if len(members) == 2]
    if not complete:
        raise ValueError("IPA has no App.framework/App and Flutter.framework/Flutter under the same Payload/*.app")
    if len(complete) > 1:
        raise ValueError("IPA has multiple top-level .app bundles containing Flutter frameworks")
    return complete[0]["App"], complete[0]["Flutter"]


def extract_ipa(ipa: Path, output: Path) -> IosFlutterBinaries:
    """Extract standard Flutter framework binaries from an IPA zip."""

    with zipfile.ZipFile(ipa) as archive:
        app_member, flutter_member = _framework_members(archive)
        output.mkdir(parents=True, exist_ok=True)
        app_path = output / "App"
        flutter_path = output / "Flutter"
        with archive.open(app_member) as source, app_path.open("wb") as target:
            shutil.copyfileobj(source, target)
        with archive.open(flutter_member) as source, flutter_path.open("wb") as target:
            shutil.copyfileobj(source, target)
        return IosFlutterBinaries(app_path, flutter_path, (app_member.filename, flutter_member.filename))


def locate_app_bundle(root: Path) -> tuple[Path, Path] | None:
    """Locate App/Flutter framework binaries under an .app or Payload tree."""

    if not root.is_dir():
        return None
    if root.name.endswith(".app"):
        candidates = [root]
    else:
        payload = root / "Payload"
        candidates = sorted((payload if payload.is_dir() else root).glob("*.app"))
    complete: list[tuple[Path, Path]] = []
    for bundle in candidates:
        app = bundle / "Frameworks" / "App.framework" / "App"
        flutter = bundle / "Frameworks" / "Flutter.framework" / "Flutter"
        if app.is_file() and flutter.is_file():
            bundle_path = bundle.resolve()
            if not all(framework.resolve().is_relative_to(bundle_path) for framework in (app, flutter)):
                raise ValueError(f"Flutter framework points outside the .app directory:{bundle}")
            complete.append((app, flutter))
    if len(complete) > 1:
        raise ValueError("directory has multiple top-level .app bundles containing Flutter frameworks; specify one")
    return complete[0] if complete else None


def extract_bundle(root: Path, output: Path) -> IosFlutterBinaries:
    """Copy Flutter framework binaries from an unpacked App/Payload tree."""

    located = locate_app_bundle(root)
    if located is None:
        raise ValueError("directory has no *.app/Frameworks/App.framework/App and Flutter.framework/Flutter")
    app_source, flutter_source = located
    output.mkdir(parents=True, exist_ok=True)
    app_path = output / "App"
    flutter_path = output / "Flutter"
    shutil.copy2(app_source, app_path)
    shutil.copy2(flutter_source, flutter_path)
    return IosFlutterBinaries(
        app_path,
        flutter_path,
        (str(app_source), str(flutter_source)),
    )


def extract_ios_input(source: Path, output: Path) -> IosFlutterBinaries:
    """Extract from an IPA or an unpacked Payload/.app directory."""

    if source.is_file() and source.suffix.lower() == ".ipa":
        return extract_ipa(source, output)
    return extract_bundle(source, output)
