"""Check bounded generic arguments through an ARM64 AOT round trip."""
import json
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]


def run(command, cwd=None):
    result = subprocess.run(command, cwd=cwd, text=True, capture_output=True, check=False)
    assert result.returncode == 0, result.stdout + result.stderr
    return result


def function_range(source):
    function = re.search(r"(?m)^\w+(?:<[^\n]*?>)? boxWithBound<[^\n]*?\([^\n]*?\) \{", source)
    assert function, source
    comment = source.rfind("// 0x", 0, function.start())
    line_end = source.find("\n", comment)
    match = re.fullmatch(r"// 0x([0-9a-fA-F]+) bytes at 0x([0-9a-fA-F]+)", source[comment:line_end])
    assert match, source[max(0, comment - 120):function.end()]
    start = int(match.group(2), 16)
    return start, start + int(match.group(1), 16), function.group()


class DefaultTypeArgumentsAotTest(unittest.TestCase):
    def test_bounded_type_defaults_require_the_proven_join(self):
        flutter = shutil.which("flutter")
        dart = shutil.which("dart")
        if flutter is None or dart is None:
            self.skipTest("requires Flutter and Dart on PATH")

        version = json.loads(subprocess.check_output([flutter, "--version", "--machine"], text=True))["dartSdkVersion"]
        source = '''class NumberBox<T extends num> {
  final T value;
  NumberBox(this.value);
}

@pragma('vm:never-inline')
NumberBox<T> boxWithBound<T extends num>(T value) => NumberBox<T>(value);

@pragma('vm:entry-point', 'call')
@pragma('vm:never-inline')
void display(int value) {
  print(boxWithBound<int>(value).value);
  print(boxWithBound<double>(2.5).value);
}

void main() => display(7);
'''

        with tempfile.TemporaryDirectory() as temporary:
            project = Path(temporary)
            (project / "lib").mkdir()
            (project / "pubspec.yaml").write_text(
                'name: type_argument_fixture\n'
                'environment:\n  sdk: ">=3.6.0 <4.0.0"\n'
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

            app = project / "compiled/arm64-v8a/app.so"
            output = project / "out"
            run([
                sys.executable, str(ROOT / "blutter.py"),
                "--dart-version", f"{version}_android_arm64",
                str(app), str(output),
            ])
            emitted_path = output / "dart/type_argument_fixture/main.dart"
            emitted = emitted_path.read_text(encoding="utf-8")
            start, end, declaration = function_range(emitted)
            self.assertIn("extends num", declaration)
            self.assertEqual(run([dart, str(emitted_path)]).stdout, "7\n2.5\n")

            image = app.read_bytes()
            guards = [
                address for address in range(start, end - 8, 4)
                if struct.unpack_from("<I", image, address)[0] == 0x35000040
            ]
            self.assertEqual(len(guards), 1, f"expected one bounded-type guard in 0x{start:x}..0x{end:x}")
            guard, = guards
            pool, join = struct.unpack_from("<II", image, guard + 4)
            self.assertEqual(pool & 0xFFC003FF, 0xF9400361)
            self.assertEqual(join, 0xF9400BA0)

            backend = ROOT / "bin" / f"blutter_dartvm{version}_android_arm64"
            variants = (
                ("wrong_pool_register", guard + 4, (pool & ~31) | 3),
                ("wrong_branch_target", guard, 0x35000060),
                ("wrong_guard_register", guard, 0x35000043),
            )
            for name, offset, word in variants:
                with self.subTest(name=name):
                    mutated = bytearray(image)
                    struct.pack_into("<I", mutated, offset, word)
                    variant = project / f"{name}.so"
                    variant.write_bytes(mutated)
                    variant_output = project / name
                    run([
                        str(backend), "-i", str(variant), "-o", str(variant_output),
                    ])
                    candidate = (variant_output / "dart/type_argument_fixture/main.dart").read_text(encoding="utf-8")
                    _, _, candidate_declaration = function_range(candidate)
                    self.assertNotIn("extends num", candidate_declaration)
                    self.assertIn(f"throw UnimplementedError('decompiled: 0x{start:x}')", candidate)


if __name__ == "__main__":
    unittest.main()
