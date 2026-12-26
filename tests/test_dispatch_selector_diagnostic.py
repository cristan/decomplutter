from __future__ import annotations

import os
import shutil
import subprocess
from pathlib import Path

import pytest


ROOT = Path(__file__).resolve().parents[1]
HEADER_ROOT = ROOT / "blutter" / "src"


def test_raw_gdt_and_unresolved_reasons_are_stable(tmp_path: Path) -> None:
    compiler = os.environ.get("CXX") or shutil.which("c++") or shutil.which("g++") or shutil.which("clang++")
    if compiler is None:
        pytest.skip("a C++20 compiler is required for the diagnostic formatter test")

    source = tmp_path / "gdt_diagnostic_test.cpp"
    source.write_text(
        '#include "DispatchSelectorDiagnostic.h"\n'
        '#include <iostream>\n'
        '#include <vector>\n'
        'int main() {\n'
        '  const std::string raw = "r0 = GDT[cid_x0 + 0x1234]()";\n'
        '  std::cout << appendDispatchSelectorDiagnostic(raw, {"openRead"}, 0, 0, true) << "\\n";\n'
        '  std::cout << appendDispatchSelectorDiagnostic(raw, {"zeta", "alpha", "zeta"}, 0, 0, true) << "\\n";\n'
        '  std::cout << appendDispatchSelectorDiagnostic(raw, {"openRead"}, 1, 2, true) << "\\n";\n'
        '  std::cout << appendDispatchSelectorDiagnostic(raw, {}, 0, 1, true) << "\\n";\n'
        '  std::cout << appendDispatchSelectorDiagnostic(raw, {}, 0, 0, false) << "\\n";\n'
        '  DispatchCallsiteArgumentDiagnostic args; args.argumentCount = 3; args.positionalCount = 3; args.signatureCompatibleNames = {"sublist"}; args.signatureUnknownNames = {"map", "sublist"}; args.signatureCompatibleUnnamedTargets = 1; args.signatureUnknownUnnamedTargets = 2;\n'
        '  std::cout << appendDispatchCallsiteArgumentDiagnostic(raw, args) << "\\n";\n'

        '  args.resolvedReceiverType = "List<int>"; args.resolvedMethodName = "sublist";\n'
        '  std::cout << appendDispatchCallsiteArgumentDiagnostic(raw, args) << "\\n";\n'
        '  DispatchCallsiteArgumentDiagnostic unresolved; unresolved.receiverTypeUnresolvedReason = "no dominating type check";\n'
        '  std::cout << appendDispatchCallsiteArgumentDiagnostic(raw, unresolved) << "\\n";\n'
        '}\n',
        encoding="utf-8",
    )
    executable = tmp_path / "gdt_diagnostic_test"
    compiled = subprocess.run(
        [compiler, "-std=c++20", "-I", str(HEADER_ROOT), str(source), "-o", str(executable)],
        capture_output=True, text=True, check=False,
    )
    assert compiled.returncode == 0, compiled.stderr
    result = subprocess.run([str(executable)], capture_output=True, text=True, check=False)
    assert result.returncode == 0, result.stderr
    lines = result.stdout.splitlines()
    assert len(lines) == 8
    assert lines[0].startswith("r0 = GDT[cid_x0 + 0x1234]()")
    assert 'candidates=["openRead"]' in lines[0]
    assert "status=single-global-name-candidate-callsite-not-proven" in lines[0]
    assert 'candidates=["alpha","zeta"]' in lines[1]
    assert "status=ambiguous-candidate-names" in lines[1]
    assert "unnamed-targets=1 unknown-table-entries=2" in lines[2]
    assert "status=incomplete-unknown-table-entries" in lines[2]
    assert "candidates=[]" in lines[3]
    assert "status=incomplete-unknown-table-entries" in lines[3]
    assert lines[4].startswith("r0 = GDT[cid_x0 + 0x1234]()")
    assert "status=not-scanned-by-emitter" in lines[4]
    assert lines[5].startswith("r0 = GDT[cid_x0 + 0x1234]()")
    assert "callsite-args count=3 positional=3" in lines[5]
    assert 'signature-compatible-candidates=["sublist"]' in lines[5]
    assert 'signature-unknown-candidates=["map","sublist"]' in lines[5]
    assert "signature-compatible-unnamed=1" in lines[5]
    assert "signature-unknown-unnamed=2" in lines[5]
    assert "status=callsite-signature-evidence-unresolved" in lines[5]
    assert 'receiver-type-proof="List<int>"' in lines[6]
    assert 'resolved-method="sublist"' in lines[6]
    assert "status=resolved-by-receiver-type-and-arguments" in lines[6]
    assert 'receiver-type-unproven="no dominating type check"' in lines[7]
    assert "status=receiver-type-evidence-unresolved" in lines[7]
