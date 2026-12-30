"""Round-trip a Dart 3.6+/3.14 AOT map lookup whose result is checked later."""
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]


def run(command, cwd=None):
    result = subprocess.run(command, cwd=cwd, text=True, capture_output=True, check=False)
    assert result.returncode == 0, result.stdout + result.stderr
    return result


class GuardedMapLookupAotTest(unittest.TestCase):
    def test_guarded_map_lookup_is_emitted_as_public_indexing(self):
        flutter = shutil.which('flutter')
        dart = shutil.which('dart')
        if flutter is None or dart is None:
            self.skipTest('requires Flutter and Dart on PATH')

        version = json.loads(subprocess.check_output(
            [flutter, '--version', '--machine'], text=True
        ))['dartSdkVersion']
        source = r'''@pragma('vm:never-inline')
int countFailures(Object input) {
  final values = Map<int, int>.from(input as Map);
  var count = 0;
  for (final key in const [1, 2]) {
    final value = values[key];
    if (value == 7) count++;
  }
  return count;
}

@pragma('vm:never-inline')
bool hasNullableKey(Map<String, Object?> values) => values.containsKey('key');

void main() {
  print(countFailures(<int, int>{1: 7}));
  print(countFailures(<int, int>{}));
  print(hasNullableKey(<String, Object?>{'key': null}));
  print(hasNullableKey(<String, Object?>{}));
}
'''

        with tempfile.TemporaryDirectory() as temporary:
            project = Path(temporary)
            (project / 'lib').mkdir()
            (project / 'pubspec.yaml').write_text(
                'name: guarded_map_lookup\n'
                'environment:\n  sdk: ">=3.0.0 <4.0.0"\n'
                'dependencies:\n  flutter:\n    sdk: flutter\n',
                encoding='utf-8',
            )
            (project / 'lib/main.dart').write_text(source, encoding='utf-8')
            run([flutter, 'pub', 'get'], cwd=project)
            run([
                flutter, 'assemble', '--output=compiled',
                '-dTargetPlatform=android-arm64', '-dBuildMode=release',
                '-dTargetFile=lib/main.dart',
                'android_aot_bundle_release_android-arm64',
            ], cwd=project)

            app = project / 'compiled/arm64-v8a/app.so'
            output = project / 'out'
            run([
                sys.executable, str(ROOT / 'blutter.py'),
                '--dart-version', f'{version}_android_arm64',
                str(app), str(output),
            ])
            emitted = (output / 'dart/guarded_map_lookup/main.dart').read_text(encoding='utf-8')
            self.assertNotIn('_getValueOrData', emitted)
            self.assertNotIn('field_10', emitted)
            self.assertIn('countFailures', emitted)
            self.assertNotIn('UnimplementedError', emitted)
            self.assertIn('containsKey', emitted)
            self.assertEqual(
                run([dart, str(output / 'dart/guarded_map_lookup/main.dart')]).stdout,
                '1\n0\ntrue\nfalse\n',
            )


if __name__ == '__main__':
    unittest.main()
