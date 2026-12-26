from __future__ import annotations

import json
from pathlib import Path

from scripts.generate_dart_dependency_closure import build_closure


def test_builds_local_package_closure_and_records_unresolved_packages(tmp_path: Path) -> None:
    source = tmp_path / "dart"
    (source / "alpha" / "lib").mkdir(parents=True)
    (source / "beta" / "lib").mkdir(parents=True)
    (source / "alpha" / "lib" / "alpha.dart").write_text(
        "import 'package:beta/beta.dart';\nimport 'package:missing/missing.dart';\n",
        encoding="utf-8",
    )
    (source / "beta" / "lib" / "beta.dart").write_text("class Beta {}\n", encoding="utf-8")

    output = tmp_path / "closure"
    receipt = build_closure(source, output, ">=3.10.0 <4.0.0", None)

    assert receipt["status"] == "incomplete"
    assert receipt["local_packages"] == ["alpha", "beta"]
    assert receipt["unresolved_external_packages"] == {"alpha": ["missing"]}
    assert (output / "packages" / "alpha" / "pubspec.yaml").is_file()
    assert json.loads((output / "dependency-closure.json").read_text())['package_count'] == 2
