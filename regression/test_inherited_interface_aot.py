"""Recover a member inherited through a unique concrete interface receiver."""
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


class InheritedInterfaceAotTest(unittest.TestCase):
    def test_unique_receiver_inherits_the_interface_member(self):
        flutter = shutil.which("flutter")
        dart = shutil.which("dart")
        if flutter is None or dart is None:
            self.skipTest("requires Flutter and Dart on PATH")

        dart_version = json.loads(subprocess.check_output([flutter, "--version", "--machine"], text=True))["dartSdkVersion"]
        source = '''
abstract class Base<E> {
  int compute(int value);
}
abstract class Reader<E> implements Base<E> {}
abstract class Shared<E> implements Base<E> {
  @override
  @pragma('vm:never-inline')
  int compute(int value) => value + 2;
}
class Child<E> extends Shared<E> implements Reader<E> {}

@pragma('vm:never-inline')
int Function(Reader<int>) withInput(int value) => (receiver) => receiver.compute(value);

@pragma('vm:entry-point', 'call')
@pragma('vm:never-inline')
void record(int value) => print(withInput(value)(Child<int>()));

void main() => record(12);
'''

        with tempfile.TemporaryDirectory() as temporary:
            project = Path(temporary)
            (project / "lib").mkdir()
            (project / "pubspec.yaml").write_text(
                'name: inherited_interface_fixture\n'
                'environment:\n  sdk: ">=3.0.0 <4.0.0"\n'
                'dependencies:\n  flutter:\n    sdk: flutter\n',
                encoding="utf-8",
            )
            (project / "lib/main.dart").write_text(source, encoding="utf-8")
            run([flutter, "pub", "get"], cwd=project)
            run([
                flutter, "assemble", "--output=compiled",
                "-dTargetPlatform=android-arm64", "-dBuildMode=release",
                "-dTargetFile=lib/main.dart",
                "android_aot_bundle_release_android-arm64",
            ], cwd=project)

            output = project / "out"
            run([
                sys.executable, str(ROOT / "blutter.py"),
                "--dart-version", f"{dart_version}_android_arm64",
                str(project / "compiled/arm64-v8a/app.so"), str(output),
            ])
            emitted_path = output / "dart/inherited_interface_fixture/main.dart"
            emitted = emitted_path.read_text(encoding="utf-8")
            reader = emitted.split("abstract class Reader", 1)[1].split("}", 1)[0]
            self.assertIn("inferred from inherited implementation", reader)
            self.assertIn("compute(", reader)
            self.assertNotIn("UnimplementedError", emitted)
            self.assertEqual(run([dart, str(emitted_path)]).stdout, "14\n")


if __name__ == "__main__":
    unittest.main()
