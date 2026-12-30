"""The values that expressions in Dart source can have, as far as DartSource can tell."""
from __future__ import annotations

from dataclasses import dataclass, field

from dart_declarations import Declaration, Library

UNKNOWN = object()


@dataclass(frozen=True)
class Argument:
    """The value that a caller passes for a parameter of the constructor, or the fallback of `parameter ?? fallback`."""
    parameter: str
    fallback: object = None
    type: str = field(default='', compare=False)


@dataclass(frozen=True)
class Calculation:
    """What operations with known ints make of an int argument, such as `(value >> 24 & 0xff) / 255`."""
    parameter: str
    # The operator and the known int of each operation, in the order in which they run.
    operations: tuple


@dataclass(frozen=True)
class EnumValue:
    enum: str
    name: str


@dataclass(frozen=True)
class TearOff:
    function: str


@dataclass(frozen=True)
class Instance:
    declaration: Declaration
    # The values of its fields, in the order of DartSource.fields.
    values: tuple


@dataclass(frozen=True)
class StaticMember:
    library: str
    class_name: str
    name: str


@dataclass(frozen=True)
class Call:
    function: StaticMember
    # Empty or the only argument.
    arguments: tuple


@dataclass(frozen=True)
class Scope:
    library: Library
    declaration: Declaration | None = None
    arguments: dict | None = None
