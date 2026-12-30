"""Project the standard SDK hash map constructor to its public API."""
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


def build_and_decompile(root, name, source, flutter, version):
    project = root / name
    (project / "lib").mkdir(parents=True)
    (project / "pubspec.yaml").write_text(
        f'name: {name}\n'
        'environment:\n  sdk: ">=3.0.0 <4.0.0"\n'
        'dependencies:\n  flutter:\n    sdk: flutter\n',
        encoding="utf-8",
    )
    (project / "lib/main.dart").write_text(source, encoding="utf-8")
    run([flutter, "pub", "get", "--offline"], cwd=project)
    run([
        flutter, "assemble", "--output=compiled",
        "-dTargetPlatform=android-arm64", "-dBuildMode=release",
        "-dTargetFile=lib/main.dart",
        "android_aot_bundle_release_android-arm64",
    ], cwd=project)
    output = project / "out"
    run([
        sys.executable, str(ROOT / "blutter.py"),
        "--dart-version", f"{version}_android_arm64",
        str(project / "compiled/arm64-v8a/app.so"), str(output),
    ])
    return output / f"dart/{name}/main.dart"


class HashMapConstructorAotTest(unittest.TestCase):
    def test_public_hashmap_constructors_keep_equality_and_identity(self):
        flutter = shutil.which("flutter")
        dart = shutil.which("dart")
        if flutter is None or dart is None:
            self.skipTest("requires Flutter and Dart on PATH")

        version = json.loads(subprocess.check_output([flutter, "--version", "--machine"], text=True))["dartSdkVersion"]
        standard_source = '''import 'dart:collection';

@pragma('vm:entry-point', 'call')
@pragma('vm:never-inline')
HashMap<String, int> makeMap() => HashMap<String, int>();

@pragma('vm:entry-point', 'call')
@pragma('vm:never-inline')
HashMap<String, int> makeIdentityMap() => HashMap<String, int>.identity();

void main() {
  print(identical(makeMap(), makeMap()));
  print(identical(makeIdentityMap(), makeIdentityMap()));
}
'''

        with tempfile.TemporaryDirectory() as temporary:
            project = Path(temporary)
            emitted_path = build_and_decompile(project, "hashmap_fixture", standard_source, flutter, version)
            emitted = emitted_path.read_text(encoding="utf-8")
            active = "\n".join(line for line in emitted.splitlines() if not line.lstrip().startswith("//"))
            self.assertIn("HashMap<String, int>()", active)
            self.assertIn("HashMap<String, int>.identity()", active)
            self.assertNotIn("_HashMap(", active)
            self.assertEqual(run([dart, str(emitted_path)]).stdout, "false\nfalse\n")

            custom_source = '''import 'dart:collection';
@pragma('vm:entry-point', 'call')
@pragma('vm:never-inline')
HashMap<String, int> makeCustomMap() => HashMap<String, int>(
  equals: (left, right) => left.toLowerCase() == right.toLowerCase(),
  hashCode: (value) => value.toLowerCase().hashCode,
  isValidKey: (value) => value is String,
);
void main() {}
'''
            custom_path = build_and_decompile(project, "hashmap_callbacks_fixture", custom_source, flutter, version)
            custom = custom_path.read_text(encoding="utf-8").split("makeCustomMap", 1)[1]
            self.assertIn("_CustomHashMap", custom)
            self.assertIn("toLowerCase", custom)
            self.assertIn("is String", custom)


if __name__ == "__main__":
    unittest.main()
