import os
from pathlib import Path
import tempfile
import unittest

from blutter import newest_mtime


class BuildFreshnessTest(unittest.TestCase):
    def test_only_the_top_level_build_directory_is_ignored(self):
        with tempfile.TemporaryDirectory() as directory:
            def write(name, timestamp):
                path = Path(directory) / name
                path.parent.mkdir(exist_ok=True, parents=True)
                path.touch()
                os.utime(path, (timestamp, timestamp))

            write('CMakeLists.txt', 1)
            write('src/main.cpp', 2)
            write('build/other/.ninja_log', 5)
            self.assertEqual(newest_mtime(directory), 2)
            write('src/build/include.h', 3)
            self.assertEqual(newest_mtime(directory), 3)
            write('CMakeLists.txt', 4)
            self.assertEqual(newest_mtime(directory), 4)
