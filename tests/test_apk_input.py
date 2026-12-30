import tempfile
import unittest
import zipfile
from pathlib import Path
from unittest.mock import patch

import blutter


class ApkFolderInputTests(unittest.TestCase):
    def test_reads_split_apks_from_a_bracketed_folder(self):
        with tempfile.TemporaryDirectory() as temporary:
            folder = Path(temporary) / 'LocalSend [1.18.1]'
            folder.mkdir()
            with zipfile.ZipFile(folder / 'base.apk', 'w') as apk:
                apk.writestr('lib/arm64-v8a/libapp.so', b'app')
            with zipfile.ZipFile(folder / 'split_config.arm64_v8a.apk', 'w') as apk:
                apk.writestr('lib/arm64-v8a/libflutter.so', b'flutter')

            def check_extracted_files(libapp_path, libflutter_path, *args, **kwargs):
                self.assertEqual(Path(libapp_path).read_bytes(), b'app')
                self.assertEqual(Path(libflutter_path).read_bytes(), b'flutter')

            with patch.object(blutter, 'main2', side_effect=check_extracted_files) as main2:
                blutter.main(str(folder), str(Path(temporary) / 'output'), False, False, False)

            main2.assert_called_once()


if __name__ == '__main__':
    unittest.main()
