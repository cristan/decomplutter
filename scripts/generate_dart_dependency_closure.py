#!/usr/bin/env python3
"""Build a reproducible local package closure for generated Dart sources.

Package URIs are included only when a matching package entry exists. The tool
copies each top-level package into packages/<name>/lib, writes path dependencies,
and records unresolved external packages without downloading or guessing versions.
"""

from __future__ import annotations

import argparse
import json
import re
import shutil
from pathlib import Path


PACKAGE_IMPORT = re.compile(r"(?m)^\s*(?:import|export|part)\s+['\"]package:([^/'\"]+)")
DIRECTIVE_URI = re.compile(r"(?m)^(\s*(?:import|export|part)\s+['\"])([^'\"]+)(['\"])" )
FLUTTER_SDK_PACKAGES = {"flutter", "flutter_localizations", "flutter_test", "flutter_web_plugins"}
SKIP_TOP_LEVEL = {"flutter", "dart", "ida_script", "build", ".dart_tool"}


def package_imports(root: Path, local_names: set[str]) -> dict[str, set[str]]:
    result: dict[str, set[str]] = {}
    for source in root.rglob("*.dart"):
        if not source.is_file():
            continue
        try:
            text = source.read_text(encoding="utf-8")
        except UnicodeDecodeError:
            continue
        package = source.relative_to(root).parts[0]
        deps = result.setdefault(package, set())
        deps.update(PACKAGE_IMPORT.findall(text))
        for match in DIRECTIVE_URI.finditer(text):
            uri = match.group(2)
            if not uri.startswith("."):
                continue
            target = (source.parent / uri).resolve()
            try:
                relative = target.relative_to(root)
            except ValueError:
                continue
            if target.is_file() and relative.parts and relative.parts[0] != package and relative.parts[0] in local_names:
                deps.add(relative.parts[0])
    return result


def rewrite_cross_package_imports(source: Path, target: Path, root: Path, package: str, local_names: set[str]) -> None:
    text = source.read_text(encoding="utf-8")
    def replace(match: re.Match[str]) -> str:
        uri = match.group(2)
        if not uri.startswith("."):
            return match.group(0)
        resolved = (source.parent / uri).resolve()
        try:
            relative = resolved.relative_to(root)
        except ValueError:
            return match.group(0)
        if not resolved.is_file() or not relative.parts or relative.parts[0] == package or relative.parts[0] not in local_names:
            return match.group(0)
        return match.group(1) + "package:" + relative.parts[0] + "/" + "/".join(relative.parts[1:]) + match.group(3)
    rewritten = DIRECTIVE_URI.sub(replace, text)
    if rewritten != text:
        target.write_text(rewritten, encoding="utf-8")


def copy_package(source: Path, target: Path, root: Path, package: str, local_names: set[str]) -> None:
    if target.exists():
        raise FileExistsError(target)
    target.mkdir(parents=True)
    lib = target / "lib"
    shutil.copytree(source, lib, symlinks=False)
    for source_file in source.rglob("*.dart"):
        rewrite_cross_package_imports(
            source_file, lib / source_file.relative_to(source), root, package, local_names
        )


def flutter_dependency_packages(flutter_root: Path | None) -> set[str]:
    packages = set(FLUTTER_SDK_PACKAGES)
    if flutter_root is None:
        return packages
    pubspec = flutter_root / "packages" / "flutter" / "pubspec.yaml"
    if not pubspec.is_file():
        return packages
    in_dependencies = False
    for line in pubspec.read_text(encoding="utf-8").splitlines():
        if line and not line.startswith(" "):
            in_dependencies = line.strip() in {"dependencies:", "dev_dependencies:"}
            continue
        if in_dependencies and line.startswith("  ") and not line.startswith("    "):
            match = re.match(r"^  ([A-Za-z0-9_-]+):", line)
            if match and match.group(1) != "sky_engine":
                packages.add(match.group(1))
    return packages


def write_pubspec(path: Path, name: str, dart_constraint: str, dependencies: dict[str, str]) -> None:
    lines = [f"name: {name}", "publish_to: none", "environment:", f"  sdk: '{dart_constraint}'"]
    if dependencies:
        lines.append("dependencies:")
        for dep in sorted(dependencies):
            value = dependencies[dep]
            if value == "flutter_sdk":
                lines.extend([f"  {dep}:", "    sdk: flutter"])
            elif value == "hosted_any":
                lines.append(f"  {dep}: any")
            else:
                lines.extend([f"  {dep}:", f"    path: {value}"])
    path.write_text("\n".join(lines) + "\n", encoding="utf-8")


def build_closure(dart_root: Path, output: Path, dart_constraint: str, flutter_root: Path | None) -> dict:
    if not dart_root.is_dir():
        raise ValueError(f"Dart source root does not exist: {dart_root}")
    if output.exists():
        raise FileExistsError(f"output already exists: {output}")

    flutter_packages = flutter_dependency_packages(flutter_root)
    top_level = {
        item.name: item for item in dart_root.iterdir()
        if item.is_dir() and not item.name.startswith(".") and item.name not in SKIP_TOP_LEVEL
        and item.name not in flutter_packages
    }
    local_names = set(top_level)
    imports_by_package = package_imports(dart_root, local_names)
    output.mkdir(parents=True)
    packages_dir = output / "packages"
    packages_dir.mkdir()
    for name, source in sorted(top_level.items()):
        copy_package(source, packages_dir / name, dart_root, name, local_names)

    graph: dict[str, list[str]] = {}
    unresolved: dict[str, list[str]] = {}
    for name in sorted(local_names):
        dependencies: dict[str, str] = {"flutter": "flutter_sdk"}
        missing: set[str] = set()
        for dependency in sorted(imports_by_package.get(name, set())):
            if dependency in FLUTTER_SDK_PACKAGES:
                dependencies[dependency] = "flutter_sdk"
            elif dependency in flutter_packages:
                dependencies[dependency] = "hosted_any"
            elif dependency in local_names:
                dependencies[dependency] = f"../{dependency}"
            else:
                missing.add(dependency)
        graph[name] = sorted(dep for dep in dependencies if dep != "flutter" and dep not in FLUTTER_SDK_PACKAGES)
        if missing:
            unresolved[name] = sorted(missing)
        write_pubspec(packages_dir / name / "pubspec.yaml", name, dart_constraint, dependencies)

    root_dependencies = {name: f"packages/{name}" for name in sorted(local_names)}
    root_dependencies["flutter"] = "flutter_sdk"
    write_pubspec(output / "pubspec.yaml", "decompiled_workspace", dart_constraint, root_dependencies)
    (output / "lib").mkdir()
    (output / "lib" / "README.md").write_text(
        "Generated Dart packages are under ../packages.\n", encoding="utf-8"
    )
    receipt = {
        "format": "decomplutter-dart-dependency-closure-v1",
        "source_root": str(dart_root.resolve()),
        "output_root": str(output.resolve()),
        "local_packages": sorted(local_names),
        "package_count": len(local_names),
        "dependency_graph": graph,
        "unresolved_external_packages": unresolved,
        "flutter_sdk_packages": sorted(FLUTTER_SDK_PACKAGES),
        "flutter_pinned_packages": sorted(flutter_packages - FLUTTER_SDK_PACKAGES),
        "status": "incomplete" if unresolved else "ready_for_pub_get",
    }
    (output / "dependency-closure.json").write_text(
        json.dumps(receipt, ensure_ascii=False, indent=2) + "\n", encoding="utf-8"
    )
    return receipt


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--dart-root", required=True, type=Path)
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument("--dart-constraint", default=">=3.10.0 <4.0.0")
    parser.add_argument("--flutter-root", type=Path)
    args = parser.parse_args()
    receipt = build_closure(
        args.dart_root.resolve(), args.output.resolve(), args.dart_constraint,
        args.flutter_root.resolve() if args.flutter_root else None,
    )
    print(json.dumps({
        "output": receipt["output_root"],
        "package_count": receipt["package_count"],
        "unresolved_external_packages": receipt["unresolved_external_packages"],
        "status": receipt["status"],
    }, ensure_ascii=False, indent=2))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
