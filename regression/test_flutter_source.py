import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

from dartvm_fetch_build import DartLibInfo
import source_classes


class LocalFlutterTest(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)
        self.flutter = self.root / 'checkout'
        self.framework = self.flutter / 'packages/flutter/lib/widgets.dart'
        self.ui = self.flutter / 'engine/src/flutter/lib/ui/ui.dart'
        for file in (self.framework, self.ui):
            file.parent.mkdir(parents=True)
            file.write_text('class Example {}')

    def classes(self):
        info = DartLibInfo('3.14.2', 'android', 'arm64')
        with patch.object(source_classes, 'checkout_sdk_lib', return_value='sdk'), \
                patch.object(source_classes, 'checkout_flutter', side_effect=AssertionError('unexpected fetch')), \
                patch.object(source_classes, 'source_classes', return_value=[('class', 'Example')]) as read:
            path = source_classes.source_classes_file([], info, str(self.root), self.flutter)
        return Path(path), read

    def test_local_cache_tracks_both_source_directories(self):
        original, read = self.classes()
        read.assert_called_once_with('sdk', str(self.flutter))
        self.assertEqual(original.parent, self.root)
        cached, read = self.classes()
        self.assertEqual(cached, original)
        read.assert_not_called()
        self.framework.write_text('class Renamed {}')
        changed, _ = self.classes()
        self.assertNotEqual(original, changed)
        self.ui.write_text('class NewWindow {}')
        self.assertNotEqual(changed, self.classes()[0])

    def test_incomplete_checkout(self):
        self.ui.unlink()
        with self.assertRaisesRegex(ValueError, 'ui.dart'):
            self.classes()

    def test_wrong_dart_version_even_when_cached(self):
        self.classes()
        version = self.flutter / 'bin/cache/dart-sdk/version'
        version.parent.mkdir(parents=True)
        version.write_text('3.11.5')
        with self.assertRaisesRegex(ValueError, '3.11.5'):
            self.classes()
