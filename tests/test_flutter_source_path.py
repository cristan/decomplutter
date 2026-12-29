import tempfile
from pathlib import Path

from source_classes import checkout_flutter, flutter_cache_name


def _fake_flutter_checkout(root: Path) -> Path:
    (root / "packages/flutter/lib/src/widgets").mkdir(parents=True)
    (root / "engine/src/flutter/lib/ui").mkdir(parents=True)
    (root / "engine/src/flutter/lib/ui/ui.dart").write_text("library dart.ui;\n", encoding="utf-8")
    return root


def test_local_flutter_checkout_is_used_without_git_fetch():
    with tempfile.TemporaryDirectory() as temporary:
        checkout = _fake_flutter_checkout(Path(temporary) / "flutter")
        assert checkout_flutter(str(checkout)) == str(checkout.resolve())


def test_local_flutter_checkout_cache_name_is_safe_and_stable():
    with tempfile.TemporaryDirectory() as temporary:
        checkout = _fake_flutter_checkout(Path(temporary) / "flutter")
        name = flutter_cache_name(str(checkout))
        assert name.startswith("local-")
        assert "/" not in name and "\\" not in name
        assert name == flutter_cache_name(str(checkout))
        (checkout / "packages/flutter/lib/src/widgets/framework.dart").write_text(
            "class Widget {}\n", encoding="utf-8"
        )
        assert name != flutter_cache_name(str(checkout))
