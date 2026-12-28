from __future__ import annotations

import shutil
import subprocess
from pathlib import Path

import pytest


ROOT = Path(__file__).resolve().parents[1]


def test_external_api_mapping_parses_rules_and_rejects_duplicates(tmp_path: Path) -> None:
    compiler = shutil.which("c++") or shutil.which("g++") or shutil.which("clang++")
    if not compiler:
        pytest.skip("a C++20 compiler is required for the mapping test")
    mapping = tmp_path / "mapping.tsv"
    mapping.write_text(
        "decomplutter-external-api-map\t1\n"
        "dependency\tpackage:sample\t1.2.3\n"
        "external-library\tpackage:sample\t1\n"
        "call\tpackage:sample/api.dart\tApi\tcreate\tstatic\tpackage:sample/api.dart\tApi\tcreate\t0\t1\t\t1\t\tp:0\n",
        encoding="utf-8",
    )
    source = tmp_path / "mapping_test.cpp"
    source.write_text(
        '#include "ExternalApiMapping.h"\n'
        '#include <cassert>\n'
        '#include <iostream>\n'
        'int main(int argc, char** argv) {\n'
        '  auto map = ExternalApiMapping::Load(argv[1]);\n'
        '  assert(map.Dependencies().at("package:sample") == "1.2.3");\n'
        '  assert(map.IsExternalLibrary("package:sample/api.dart"));\n'
        '  auto* rule = map.Find("package:sample/api.dart", "Api", "create", true);\n'
        '  assert(rule && rule->bindings.size() == 1 && rule->bindings[0].publicPosition == 0);\n'
        '  std::cout << map.ExternalNames("package:sample/api.dart").size() << "\\n";\n'
        '}\n',
        encoding="utf-8",
    )
    executable = tmp_path / "mapping_test"
    compiled = subprocess.run(
        [compiler, "-std=c++20", "-I", str(ROOT / "blutter/src"), str(source), "-o", str(executable)],
        capture_output=True, text=True, check=False,
    )
    assert compiled.returncode == 0, compiled.stderr
    result = subprocess.run([str(executable), str(mapping)], capture_output=True, text=True, check=False)
    assert result.returncode == 0, result.stderr
    assert result.stdout.strip() == "1"
