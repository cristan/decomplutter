from pathlib import Path
import tempfile
import unittest

from blutter import names_flutter_libraries


class FlutterLibraryTest(unittest.TestCase):
    def has_names(self, data):
        with tempfile.TemporaryDirectory() as directory:
            snapshot = Path(directory) / 'app.so'
            snapshot.write_bytes(data)
            return names_flutter_libraries(snapshot)

    def test_snapshots_with_and_without_widgets(self):
        for library in (b'src/services/message_codec.dart', b'src/widgets/framework.dart', b'services.dart'):
            with self.subTest(library=library):
                self.assertTrue(self.has_names(b'\x00\xffpackage:flutter/' + library + b'\x00'))

    def test_incomplete_names_and_other_packages(self):
        for data in (b'', b'dart:core', b'package:flutter/', b'package:flutter/src/x\x00.dart',
                     b'package:flutter_test/src/widgets/framework.dart', b'package:flutter/services.dart.bak'):
            with self.subTest(data=data):
                self.assertFalse(self.has_names(data))
