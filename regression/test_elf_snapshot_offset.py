"""Exercise snapshot metadata lookup without requiring an ELF linker."""
from pathlib import Path
import struct
import tempfile
import unittest

from extract_dart_info import extract_snapshot_hash_flags


def snapshot_elf(symbol, *, base, file_bytes=256, conflicting=False):
    """A little-endian ELF64 file with one exported symbol and a load segment."""
    strings = b'\0.strtab\0.dynsym\0.data\0' + symbol + b'\0'
    data = bytearray(1024)
    names, symbols, snapshot = 448, 512, 768
    ident = b'\x7fELF\x02\x01\x01'
    struct.pack_into('<16sHHIQQQIHHHHHH', data, 0, ident, 3, 183, 1, 0, 64, 192, 0, 64, 56, 2 if conflicting else 1, 64, 4, 1)
    struct.pack_into('<IIQQQQQQ', data, 64, 1, 4, snapshot, base, base, file_bytes, 256, 1)
    if conflicting:
        struct.pack_into('<IIQQQQQQ', data, 120, 1, 4, 640, base, base, 256, 256, 1)
    # The section names and the dynamic symbol name share a string table.
    struct.pack_into('<IIQQQQIIQQ', data, 256, strings.index(b'.strtab'), 3, 0, 0, names, len(strings), 0, 0, 1, 0)
    struct.pack_into('<IIQQQQIIQQ', data, 320, strings.index(b'.dynsym'), 11, 0, 0, symbols, 48, 1, 1, 8, 24)
    struct.pack_into('<IIQQQQIIQQ', data, 384, strings.index(b'.data'), 1, 2, base, snapshot, 256, 0, 0, 1, 0)
    data[names:names + len(strings)] = strings
    struct.pack_into('<IBBHQQ', data, symbols + 24, strings.index(symbol), 17, 0, 3, base, 256)
    metadata = b'0123456789abcdef0123456789abcdef product no-code_comments\0'
    data[snapshot + 20:snapshot + 20 + len(metadata)] = metadata
    return data


class SnapshotOffsetTest(unittest.TestCase):
    def read(self, name, **options):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / 'libapp.so'
            path.write_bytes(snapshot_elf(name, **options))
            return extract_snapshot_hash_flags(path)

    def test_translates_both_snapshot_symbol_names(self):
        for name in (b'_kDartVmSnapshotData', b'_kDartSnapshotData'):
            with self.subTest(name=name):
                self.assertEqual(self.read(name, base=0x402000),
                                 ('0123456789abcdef0123456789abcdef', ['product', 'no-code_comments']))

    def test_snapshot_extends_past_the_segment(self):
        with self.assertRaises(ValueError):
            self.read(b'_kDartSnapshotData', base=768, file_bytes=32)

    def test_conflicting_offsets(self):
        with self.assertRaises(ValueError):
            self.read(b'_kDartSnapshotData', base=768, conflicting=True)
