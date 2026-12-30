from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

import blutter
from dartvm_fetch_build import DartLibInfo


class JobsTest(unittest.TestCase):
    def test_invalid_worker_counts(self):
        for args in (['--jobs', '0'], ['--jobs', '65'], ['--jobs', 'two'],
                     ['--jobs', '2', '--no-analysis'], ['--jobs', '1', '--vs-sln']):
            with self.subTest(args=args):
                result = subprocess.run([sys.executable, blutter.__file__, 'missing', 'out', *args],
                                        text=True, capture_output=True)
                self.assertEqual(result.returncode, 2)
                self.assertIn('--jobs', result.stderr)
                self.assertNotIn('unrecognized arguments', result.stderr)

    def test_passes_only_explicit_counts_to_the_native_analyzer(self):
        with tempfile.TemporaryDirectory() as directory:
            binary = Path(directory) / 'analyzer'
            binary.touch()
            for jobs in (None, 1):
                with self.subTest(jobs=jobs):
                    info = DartLibInfo('3.14.2', 'android', 'arm64')
                    inputs = blutter.BlutterInput('app.so', info, directory, False, False, False, [], jobs=jobs)
                    inputs.blutter_file = str(binary)
                    with (patch.object(blutter, 'newest_mtime', return_value=0),
                            patch.object(blutter, 'names_flutter_libraries', return_value=False),
                            patch.object(blutter, 'source_options', return_value=['--dart-sdk-lib', 'sdk']),
                            patch.object(blutter.subprocess, 'run') as run):
                        blutter.build_and_run(inputs)
                    expected = [str(binary), '-i', 'app.so', '-o', directory]
                    run.assert_called_once_with(expected
                                                + ([] if jobs is None else ['--jobs', '1'])
                                                + ['--dart-sdk-lib', 'sdk'], check=True)
