import io
import os
import re
import requests
import sys
import zipfile
import zlib
from pathlib import Path
from struct import unpack

from elftools.elf.elffile import ELFFile

from macho_input import find_dart_snapshot_source, inspect_macho_image, macho_symbol_file_offset


SNAPSHOT_DATA_SYMBOLS = (
    "_kDartVmSnapshotData",
    "_kDartSnapshotData",
    "__kDartVmSnapshotData",
    "__kDartSnapshotData",
)


def _snapshot_data_offset(elf: ELFFile) -> int:
    symbol = None
    for section_name in (".dynsym", ".symtab"):
        section = elf.get_section_by_name(section_name)
        if section is None:
            continue
        candidates = []
        for name in SNAPSHOT_DATA_SYMBOLS:
            candidates.extend(section.get_symbol_by_name(name) or ())
        if candidates:
            values = {int(candidate["st_value"]) for candidate in candidates}
            if len(values) != 1:
                raise ValueError("ELF snapshot data symbols resolve to conflicting addresses")
            symbol = candidates[0]
            break
    if symbol is None:
        raise ValueError("Cannot find Dart VM or isolate snapshot data symbol in ELF")
    offsets = list(elf.address_offsets(int(symbol["st_value"])))
    if not offsets:
        raise ValueError("ELF snapshot data symbol is not file-backed")
    return offsets[0]


def _read_snapshot_header(stream, data_offset: int, file_size: int) -> tuple[str, list[str]]:
    header_offset = data_offset + 20
    if data_offset < 0 or header_offset + 33 > file_size:
        raise ValueError("Dart snapshot data header is truncated")
    stream.seek(header_offset)
    snapshot_hash_bytes = stream.read(32)
    if len(snapshot_hash_bytes) != 32 or re.fullmatch(rb"[0-9a-fA-F]{32}", snapshot_hash_bytes) is None:
        raise ValueError("Dart snapshot hash is missing or malformed")
    flags_bytes = stream.read(min(256, file_size - header_offset - 32))
    terminator = flags_bytes.find(b"\0")
    if terminator < 0:
        raise ValueError("Dart snapshot flags are not NUL terminated")
    try:
        snapshot_hash = snapshot_hash_bytes.decode("ascii")
        flag_text = flags_bytes[:terminator].decode("ascii").strip()
    except UnicodeDecodeError as error:
        raise ValueError("Dart snapshot metadata is not ASCII") from error
    return snapshot_hash, flag_text.split() if flag_text else []


def _elf_snapshot_hash_flags(stream) -> tuple[str, list[str]]:
    elf = ELFFile(stream)
    data_offset = _snapshot_data_offset(elf)
    file_size = stream.seek(0, os.SEEK_END)
    return _read_snapshot_header(stream, data_offset, file_size)


def _macho_snapshot_hash_flags(payload: bytes) -> tuple[str, list[str]]:
    data_offset, _ = macho_symbol_file_offset(payload, SNAPSHOT_DATA_SYMBOLS)
    stream = io.BytesIO(payload)
    return _read_snapshot_header(stream, data_offset, len(payload))


def extract_snapshot_hash_flags(libapp_file: str) -> tuple[str, list[str]]:
    """Read snapshot version metadata from Android ELF or iOS App.framework."""

    path = Path(libapp_file)
    with path.open("rb") as stream:
        magic = stream.read(4)
        if magic == b"\x7fELF":
            return _elf_snapshot_hash_flags(stream)

    source = find_dart_snapshot_source(path)
    if source.kind.startswith("direct-"):
        offsets = dict(source.symbols)
        data_offset = (
            offsets.get("vm-snapshot-data")
            or offsets.get("snapshot-data")
            or offsets.get("isolate-snapshot-data")
        )
        if data_offset is None:
            raise ValueError("Direct Mach-O snapshot layout has no data symbol")
        with path.open("rb") as stream:
            file_size = stream.seek(0, os.SEEK_END)
            return _read_snapshot_header(stream, data_offset, file_size)
    assert source.note is not None
    payload_offset = source.image.slice_offset + source.note.offset
    with path.open("rb") as stream:
        stream.seek(payload_offset)
        payload = stream.read(source.note.size)
    if len(payload) != source.note.size:
        raise ValueError("__dart_app_snap payload is truncated")
    if payload.startswith(b"\x7fELF"):
        return _elf_snapshot_hash_flags(io.BytesIO(payload))
    if payload.startswith(b"\xcf\xfa\xed\xfe"):
        return _macho_snapshot_hash_flags(payload)
    raise ValueError("__dart_app_snap payload is neither ELF nor a supported Mach-O image")


def extract_libflutter_info(libflutter_file):
    path = Path(libflutter_file)
    with path.open("rb") as stream:
        magic = stream.read(4)

    if magic == b"\x7fELF":
        with path.open("rb") as stream:
            elf = ELFFile(stream)
            if elf.header.e_machine == "EM_AARCH64":
                arch = "arm64"
            elif elf.header.e_machine == "EM_IA_64":
                arch = "x64"
            else:
                raise ValueError(f"Unsupported ELF architecture: {elf.header.e_machine}")
            section = elf.get_section_by_name(".rodata")
            if section is None:
                raise ValueError("Flutter ELF is missing .rodata")
            data = section.data()
        engine_ids = list(dict.fromkeys(value.decode() for value in re.findall(rb"\x00([a-f\d]{40})(?=\x00)", data)))
        if len(engine_ids) != 2:
            raise ValueError(f"Expected two Flutter engine ids, found {len(engine_ids)}")
        match = re.search(rb"\x00([\d\w.\\-]+) \((stable|beta|dev)\)", data)
        dart_version = match.group(1).decode() if match else None
        return engine_ids, dart_version, arch, "android"

    info = inspect_macho_image(path)
    if info.encrypted:
        raise ValueError(
            f"Flutter.framework/Flutter arm64 slice is encrypted (cryptid={info.encryption_cryptid})"
        )
    with path.open("rb") as stream:
        stream.seek(info.slice_offset)
        data = stream.read(info.slice_size)
    engine_ids = list(
        dict.fromkeys(
            value.decode()
            for value in re.findall(rb"(?<![a-fA-F0-9])([a-fA-F0-9]{40})(?![a-fA-F0-9])", data)
        )
    )
    match = re.search(
        rb"(?<![\w.])([\d]+\.[\d]+\.[\d]+(?:[-+][\w.]+)?) \((stable|beta|dev)\)",
        data,
    )
    dart_version = match.group(1).decode() if match else None
    return engine_ids, dart_version, "arm64", "ios"


def get_dart_sdk_url_size(engine_ids):
    for engine_id in engine_ids:
        url = f"https://storage.googleapis.com/flutter_infra_release/flutter/{engine_id}/dart-sdk-windows-x64.zip"
        resp = requests.head(url, timeout=15)
        if resp.status_code == 200:
            return engine_id, url, int(resp.headers.get("Content-Length", "0"))
    return None, None, None


def get_dart_commit(url):
    if not url:
        return None, None
    commit_id = None
    dart_version = None
    fp = None
    with requests.get(url, headers={"Range": "bytes=0-4096"}, stream=True, timeout=30) as response:
        if response.status_code // 100 == 2:
            fp = io.BytesIO(next(response.iter_content(chunk_size=4096), b""))
    if fp is not None:
        while fp.tell() < 4096 - 30 and (commit_id is None or dart_version is None):
            header = fp.read(30)
            if len(header) < 30:
                break
            _, _, _, method, _, _, _, compressed_size, _, filename_len, extra_len = unpack("<IHHHHHIIIHH", header)
            filename = fp.read(filename_len)
            if len(filename) != filename_len:
                break
            fp.seek(extra_len, io.SEEK_CUR)
            payload = fp.read(compressed_size)
            if len(payload) != compressed_size:
                break
            if method != zipfile.ZIP_DEFLATED:
                raise ValueError("Unexpected Dart SDK archive compression method")
            if filename == b"dart-sdk/revision":
                commit_id = zlib.decompress(payload, wbits=-zlib.MAX_WBITS).decode().strip()
            elif filename == b"dart-sdk/version":
                dart_version = zlib.decompress(payload, wbits=-zlib.MAX_WBITS).decode().strip()
    return commit_id, dart_version


def extract_dart_info(libapp_file: str, libflutter_file: str):
    app_path, flutter_path = Path(libapp_file), Path(libflutter_file)
    with app_path.open("rb") as stream:
        app_magic = stream.read(4)
    with flutter_path.open("rb") as stream:
        flutter_magic = stream.read(4)
    app_is_elf = app_magic == b"\x7fELF"
    flutter_is_elf = flutter_magic == b"\x7fELF"
    if app_is_elf != flutter_is_elf:
        raise ValueError("App and Flutter framework input formats do not match")
    snapshot_hash, flags = extract_snapshot_hash_flags(libapp_file)
    engine_ids, dart_version, arch, os_name = extract_libflutter_info(libflutter_file)
    if app_is_elf:
        if arch != "arm64":
            raise ValueError(f"Unsupported Android AOT architecture: {arch}")
    else:
        app_info = find_dart_snapshot_source(app_path).image
        flutter_info = inspect_macho_image(flutter_path)
        if app_info.architecture != "arm64" or flutter_info.architecture != "arm64":
            raise ValueError("App.framework and Flutter.framework must both contain arm64 slices")
        if flutter_info.encrypted:
            raise ValueError(
                f"Flutter.framework/Flutter arm64 slice is encrypted (cryptid={flutter_info.encryption_cryptid})"
            )
    if dart_version is None:
        if not engine_ids:
            raise ValueError("Cannot infer Dart version because Flutter framework has no engine id")
        _, sdk_url, _ = get_dart_sdk_url_size(engine_ids)
        _, dart_version = get_dart_commit(sdk_url)
        if dart_version is None:
            raise ValueError("Could not determine the Dart version from the Flutter engine")
    return dart_version, snapshot_hash, flags, arch, os_name


if __name__ == "__main__":
    libdir = sys.argv[1]
    libapp_file = os.path.join(libdir, "libapp.so")
    libflutter_file = os.path.join(libdir, "libflutter.so")
    print(extract_dart_info(libapp_file, libflutter_file))
