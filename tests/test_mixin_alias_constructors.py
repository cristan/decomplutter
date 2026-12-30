"""Named mixin applications forward the superclass's generative constructors."""
import json

from source_classes import DartSource, UNKNOWN, constructor_lines


def source_for(tmp_path, **libraries):
    entries = {}
    for name, content in libraries.items():
        (tmp_path / f"{name}.dart").write_text(content)
        entries[name] = {"uri": f"{name}.dart"}
    (tmp_path / "libraries.json").write_text(json.dumps({
        "vm_common": {"libraries": {}}, "vm": {"libraries": entries},
    }))
    return DartSource(str(tmp_path), None)


def test_initializer_on_top_of_empty_mixin_constructor(tmp_path):
    source = source_for(tmp_path, base="""
abstract class Root<T> { const Root(); }
""", layer="""
import 'dart:base';
mixin View<T> {}
abstract class ReadOnly<T> = Root<T> with View<T>;
""", consumer="""
import 'dart:layer';
class Mirror<T> extends ReadOnly<T> {
  final T _target;
  Mirror(T input) : _target = input;
  T get target => _target;
}
""")
    mirror = source.library("dart:consumer").declarations["Mirror"]
    ctor = mirror.constructor_named("")
    assert constructor_lines(source, mirror, ctor, ctor.parameters) == [
        ("constructor", "", "", ""),
        ("parameter", "input", "positional", "required", "null"),
        ("value", "argument input"),
    ]


def test_forwarded_named_constructor_defaults_keep_declaring_scope(tmp_path):
    source = source_for(tmp_path, base="""
const int _default = 19;
class Parent {
  final int key;
  final int size;
  const Parent.named(this.key, {this.size = _default});
  Parent._private() : key = 0, size = 0;
  factory Parent.make(int key) => Parent.named(key);
}
""", layer="""
import 'dart:base';
const int _default = 33;
mixin Marker {}
mixin WithField { final int count = 7; }
class View = Parent with Marker;
class Next = View with WithField;
class Child extends Next { Child(super.key, {super.size}) : super.named(); }
""")
    lib = source.library("dart:layer")
    view, next_view, child = (lib.declarations[name] for name in ("View", "Next", "Child"))
    assert view.constructor_named("named").is_const
    assert not next_view.constructor_named("named").is_const
    assert source.instance(child, "", [5], {}).values == (5, 19, 7)
    assert source.instance(child, "", [5], {"size": 8}).values == (5, 8, 7)
    assert source.instance(view, "named", [], {}) is UNKNOWN
    assert source.instance(view, "named", [5], {"unknown": 1}) is UNKNOWN
    assert source.instance(view, "named", [5, 6], {}) is UNKNOWN
    for name in ("", "make", "_private"):
        assert source.instance(view, name, [], {}) is UNKNOWN
    assert source.fields_set_by(lib.uri, "Next", "named", "size") == frozenset({("", "size")})


def test_no_factory_forwarding_or_guessed_default_constructor(tmp_path):
    source = source_for(tmp_path, example="""
class NamedOnly { NamedOnly.named(); }
class FactoryOnly { factory FactoryOnly() => throw 1; }
mixin Marker {}
class Alias = NamedOnly with Marker;
class NoDefault = FactoryOnly with Marker;
class MissingBase = Undeclared with Marker;
class MissingMixin = NamedOnly with Unresolved;
class Ordinary extends NamedOnly with Marker { Ordinary.complex() : super.named(); }
class PrivateBase { PrivateBase._inside(); }
class PrivateAlias = PrivateBase with Marker;
""")
    lib = source.library("dart:example")
    assert source.instance(lib.declarations["PrivateAlias"], "_inside", [], {}) is not UNKNOWN
    assert lib.declarations["Alias"].constructor_named("named") is not None
    assert lib.declarations["Ordinary"].constructor_named("named") is None
    for name in ("Alias", "NoDefault", "MissingBase", "MissingMixin", "Ordinary"):
        assert source.instance(lib.declarations[name], "", [], {}) is UNKNOWN
    assert source.instance(lib.declarations["MissingMixin"], "named", [], {}) is UNKNOWN


def test_private_constructor_of_alias_stays_inside_its_library(tmp_path):
    source = source_for(tmp_path, base="""
class Parent { Parent._inside(this.value); final int value; }
mixin M {}
class View = Parent with M;
class Local extends View { Local() : super._inside(3); }
""", consumer="""
import 'dart:base';
class Outside extends View { Outside() : super._inside(4); }
""")
    base = source.library("dart:base")
    other = source.library("dart:consumer")
    assert source.instance(base.declarations["Local"], "", [], {}).values == (3,)
    assert source.instance(other.declarations["Outside"], "", [], {}) is UNKNOWN


def test_required_named_and_optional_positional_are_forwarded_separately(tmp_path):
    source = source_for(tmp_path, sample="""
class Base {
  final int value;
  Base({required this.value});
  Base.fallback([this.value = 12]);
}
mixin M {}
class Alias = Base with M;
""")
    alias = source.library("dart:sample").declarations["Alias"]
    assert source.instance(alias, "", [], {"value": 8}).values == (8,)
    assert source.instance(alias, "", [], {}) is UNKNOWN
    assert source.instance(alias, "fallback", [], {}).values == (12,)
    assert source.instance(alias, "fallback", [14], {}).values == (14,)
    assert source.instance(alias, "fallback", [], {"value": 8}) is UNKNOWN
