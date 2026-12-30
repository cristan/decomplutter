import contextlib
import io
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch
import zipfile

import blutter


APP = 'lib/arm64-v8a/libapp.so'
ENGINE = 'lib/arm64-v8a/libflutter.so'


class ApkInputTest(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)
        self.out = self.root / 'out'

    def apk(self, name, entries):
        path = self.root / name
        with zipfile.ZipFile(path, 'w') as archive:
            for entry, data in entries.items():
                archive.writestr(entry, data)
        return str(path)

    def run_cli(self, apk, *options):
        blutter.cli([apk, str(self.out), *options])

    def test_single_apk(self):
        apk = self.apk('app.apk', {APP: b'app', ENGINE: b'engine'})
        app, engine = blutter.extract_libs_from_apk(apk, self.out)
        self.assertEqual(Path(app).read_bytes(), b'app')
        self.assertEqual(Path(engine).read_bytes(), b'engine')

    def test_only_extract_the_requested_arm64_libraries(self):
        base = self.apk('base.apk', {'lib/x86/libapp.so': b'other'})
        app = self.apk('app.apk', {APP: b'app'})
        engine = self.apk('engine.apk', {ENGINE: b'engine'})
        with patch.object(blutter, 'main2') as analyze:
            self.run_cli(base, '--split-apk', engine, '--split-apk', app, '--vs-sln')
        self.assertEqual((self.out / APP).read_bytes(), b'app')
        self.assertEqual((self.out / ENGINE).read_bytes(), b'engine')
        self.assertFalse((self.out / 'lib/x86').exists())
        analyze.assert_called_once()

    def test_reject_duplicate_library_before_extracting(self):
        base = self.apk('base.apk', {APP: b'app'})
        split = self.apk('split.apk', {APP: b'another app', ENGINE: b'engine'})
        with self.assertRaisesRegex(SystemExit, 'more than one copy of .*libapp'):
            self.run_cli(base, '--split-apk', split, '--vs-sln')
        self.assertFalse(self.out.exists())

    def test_missing_library(self):
        app = self.apk('app.apk', {APP: b'app'})
        with self.assertRaisesRegex(SystemExit, 'libflutter'):
            self.run_cli(app)

    def test_incompatible_engine(self):
        app = self.apk('app.apk', {APP: b'app'})
        engine = self.apk('engine.apk', {ENGINE: b'\0' + b'a' * 32 + b'\0'})
        info = blutter.DartLibInfo('3.14.2', 'android', 'arm64', snapshot_hash='b' * 32)
        with patch.object(blutter, 'get_dart_lib_info', return_value=info):
            with self.assertRaisesRegex(SystemExit, 'snapshot versions'):
                self.run_cli(app, '--split-apk', engine)

    def test_reject_split_without_apk_mode(self):
        for source, options in [('libs', []), ('app.apk', ['--dart-version', '3.14.2_android_arm64'])]:
            with self.subTest(source=source), contextlib.redirect_stderr(io.StringIO()) as errors:
                with self.assertRaises(SystemExit):
                    self.run_cli(source, '--split-apk', 'split.apk', *options)
                self.assertIn('--split-apk requires', errors.getvalue())
