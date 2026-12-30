"""Lists the classes of Flutter and the Dart SDK from their source, for the names of fields and parameters, which a compiled app has lost."""
from __future__ import annotations

import collections
import functools
import hashlib
import json
import operator
import os
import re
import struct
import subprocess
import tempfile

import dart_declarations
import private_calls
import source_values
from dart_declarations import Constructor, Declaration, Field, Function, Import, Library, Parameter, Parser, forwarded, is_function_type
from private_calls import NOTHING, Alternatives, NamedArgument, Operation, PrivateCalls
from source_values import UNKNOWN, Argument, Calculation, Call, EnumValue, Instance, Scope, StaticMember, TearOff
from dartvm_fetch_build import GIT_CMD, SDK_DIR, DartLibInfo, checkout_sdk_lib

FLUTTER_GIT_URL = 'https://github.com/flutter/flutter.git'
PACKAGE_DIR = 'packages/flutter/lib'
DART_UI_DIR = 'engine/src/flutter/lib/ui'

OPERATIONS = {'+': operator.add, '-': operator.sub, '*': operator.mul, '/': operator.truediv, '&': operator.and_, '|': operator.or_, '>>': operator.rshift, '<<': operator.lshift}
DART_CORE = Import('dart:core', None, None, set())
DOUBLE_CONSTANTS = {'infinity': float('inf'), 'negativeInfinity': float('-inf'), 'nan': float('nan'), 'maxFinite': 1.7976931348623157e+308}


def checkout_flutter(commit: str) -> str | None:
    """Returns the directory with Flutter's source at the commit, or nothing when it can't be downloaded."""
    checkout_dir = os.path.join(SDK_DIR, 'flutter-' + commit)
    if os.path.exists(checkout_dir):
        return checkout_dir
    os.makedirs(SDK_DIR, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=SDK_DIR) as temporary_dir:
        directory = os.path.join(temporary_dir, 'flutter')
        for command in (['init', directory],
                        ['-C', directory, 'remote', 'add', 'origin', FLUTTER_GIT_URL],
                        ['-C', directory, 'sparse-checkout', 'set', '--no-cone', f'/{PACKAGE_DIR}/', f'/{DART_UI_DIR}/*.dart'],
                        ['-C', directory, 'fetch', '--depth', '1', '--filter=blob:none', 'origin', commit],
                        ['-C', directory, 'checkout', 'FETCH_HEAD']):
            if subprocess.run([GIT_CMD, *command], capture_output=True).returncode != 0:
                return None
        # shutil.rmtree can't delete Git's read-only files on Windows, but TemporaryDirectory can.
        os.rename(os.path.join(directory, '.git'), os.path.join(temporary_dir, '.git'))
        try:
            os.rename(directory, checkout_dir)
        except OSError:
            # Fails when another decompilation has downloaded it in the meantime.
            if not os.path.exists(checkout_dir):
                raise
    return checkout_dir


def as_declared(value, declared_type: str):
    """Returns the value that a variable of the type holds, which is a double for `double elevation = 0`."""
    return float(value) if type(value) is int and declared_type in ('double', 'double?') else value


def text_of(value) -> str:
    """Returns the text by which decomplutter compares a constant with one of the app, or an empty text for a value that isn't known."""
    if isinstance(value, Argument):
        return f'argument {value.parameter}'
    if isinstance(value, Calculation):
        operations = value.operations if value.operations[0][0] == '>>' else (('>>', 0), *value.operations)
        symbols, numbers = zip(*operations)
        return ' '.join(('bits', value.parameter, *map(str, numbers))) if symbols == ('>>', '&', '/') else ''
    if isinstance(value, EnumValue):
        return f'{value.enum}.{value.name}'
    if isinstance(value, TearOff):
        return f'function {value.function}'
    if isinstance(value, float):
        return 'double ' + struct.pack('>d', value).hex()
    if isinstance(value, str):
        return f'"{value}"'
    if isinstance(value, (Instance, tuple)):
        parts = [text_of(part) for part in (value.values if isinstance(value, Instance) else value)]
        if '' in parts or any(part.startswith(('argument ', 'bits ')) for part in parts):
            return ''
        return f'{value.declaration.name}({", ".join(parts)})' if isinstance(value, Instance) else f'[{", ".join(parts)}]'
    if value is None:
        return 'null'
    if type(value) in (bool, int):
        return str(value).lower()
    return ''


def vm_library_files(sdk_lib_dir: str) -> dict[str, list[str]]:
    """Returns the files of each library that libraries.json lists for the VM, such as dart:core, with its patches and the parts of both."""
    with open(os.path.join(sdk_lib_dir, 'libraries.json'), encoding='utf-8') as f:
        targets = json.load(f)
    libraries = {**targets['vm_common']['libraries'], **targets['vm']['libraries']}
    files_of_library = {}
    for name, library in libraries.items():
        patches = library.get('patches', [])
        files = []
        for path in [library['uri']] + ([patches] if isinstance(patches, str) else patches):
            path = os.path.join(sdk_lib_dir, path)
            files.append(path)
            with open(path, encoding='utf-8', errors='replace') as f:
                for part in re.findall(r'^part\s+["\']([^"\']+)["\']\s*;', f.read(), re.MULTILINE):
                    files.append(os.path.normpath(os.path.join(os.path.dirname(path), part)))
        files_of_library['dart:' + name] = files
    return files_of_library


class DartSource:
    def __init__(self, sdk_lib_dir: str, flutter_dir: str | None):
        """Without the directory with Flutter's source, it has only the libraries of the Dart SDK."""
        self.sdk_files = vm_library_files(sdk_lib_dir)
        self.flutter_dir = flutter_dir
        self.libraries: dict[str, Library] = {}
        self.known_fields_set_by: dict[tuple[str, str, str, str | int], frozenset[tuple[str, str]] | None] = {}

    def files_of(self, uri: str) -> list[str]:
        if uri in self.sdk_files:
            return self.sdk_files[uri]
        if self.flutter_dir is not None and uri == 'dart:ui':
            return [os.path.join(self.flutter_dir, DART_UI_DIR, 'ui.dart')]
        if self.flutter_dir is not None and uri.startswith('package:flutter/'):
            return [os.path.join(self.flutter_dir, PACKAGE_DIR, *uri.split('/')[1:])]
        return []

    def library(self, uri: str) -> Library | None:
        files = list(self.files_of(uri))
        if not files:
            return None
        if uri not in self.libraries:
            library = self.libraries[uri] = Library(uri)
            for file in files:
                with open(file, encoding='utf-8') as f:
                    parser = Parser(f.read(), library)
                parser.file()
                parts = [os.path.normpath(os.path.join(os.path.dirname(file), part)) for part in parser.parts]
                files += [part for part in parts if part not in files]
            # Parts may declare a base class after an alias that uses it.
            for declaration in library.declarations.values():
                if declaration.is_mixin_alias:
                    self._forward_mixin_constructors(declaration, set())
        return self.libraries[uri]

    def _forward_mixin_constructors(self, declaration: Declaration, visiting: set[int]) -> None:
        """Install only the generative constructors forwarded by `class C = S with M;`."""
        if declaration.constructors or id(declaration) in visiting:
            return
        visiting.add(id(declaration))
        base = self.class_named(declaration.library, declaration.superclass)
        mixins = [self.class_named(declaration.library, name) for name in declaration.mixins]
        if base is None or not base.is_fully_parsed or any(m is None or not m.is_fully_parsed for m in mixins):
            return
        if base.is_mixin_alias:
            self._forward_mixin_constructors(base, visiting)
        for name, constructor in base.constructors.items():
            if constructor.is_external or (name.startswith('_') and base.library is not declaration.library):
                continue
            # Super formals keep types and defaults in the declaring library.
            parameters = [Parameter(p.name, '', 'super', p.is_named, p.is_required, None) for p in constructor.parameters]
            callee = f'super.{name}' if name else 'super'
            is_const = constructor.is_const and not any(m.fields for m in mixins)
            declaration.constructors[name] = Constructor(
                name, is_const, parameters, super_name=name,
                used_names={p.name for p in parameters},
                destinations={p.name: {(callee, p.name if p.is_named else index)} for index, p in enumerate(parameters)},
            )

    def all_libraries(self) -> list[Library]:
        uris = list(self.sdk_files)
        if self.flutter_dir is None:
            return [self.library(uri) for uri in sorted(uris)]
        uris.append('dart:ui')
        package_dir = os.path.join(self.flutter_dir, PACKAGE_DIR)
        for directory, _, files in os.walk(package_dir):
            for file in files:
                if file.endswith('.dart'):
                    uris.append('package:flutter/' + os.path.relpath(os.path.join(directory, file), package_dir).replace(os.sep, '/'))
        return [self.library(uri) for uri in sorted(uris)]

    @staticmethod
    def imported_uri(library: Library, uri: str) -> str:
        if ':' in uri:
            return uri
        directory = os.path.dirname(library.uri.removeprefix('package:'))
        return 'package:' + os.path.normpath(os.path.join(directory, uri)).replace(os.sep, '/')

    @staticmethod
    def declared_in(library: Library, name: str):
        return library.declarations.get(name) or library.constants.get(name) or name in library.function_types or library.named_types.get(name) or any(function.name == name for function in library.functions)

    def imported(self, library: Library, directives: list[Import], name: str, visited: set[str]):
        """Returns the declaration or constant that imports or exports of a library give a name, and its library."""
        for directive in directives:
            uri = self.imported_uri(library, directive.uri)
            if name in directive.hidden or (directive.shown is not None and name not in directive.shown) or uri in visited:
                continue
            visited.add(uri)
            imported = self.library(uri)
            if imported is None:
                continue
            if declared := self.declared_in(imported, name):
                return declared, imported
            exported = self.imported(imported, imported.exports, name, visited)
            if exported != (None, None):
                return exported
        return None, None

    @functools.cache
    def resolve_in(self, uri: str, name: str, prefix: str | None):
        library = self.library(uri)
        if prefix is None and (declared := self.declared_in(library, name)):
            return declared, library
        if name.startswith('_'):
            return None, None
        directives = [directive for directive in library.imports if directive.prefix == prefix]
        return self.imported(library, directives + ([DART_CORE] if prefix is None else []), name, set())

    def resolve(self, library: Library, name: str, prefix: str | None = None):
        """Returns the declaration or constant that a name means in a library, and its library, or nothing when Flutter and the Dart SDK lack it."""
        return self.resolve_in(library.uri, name, prefix)

    def resolve_type(self, library: Library, type_name: str):
        """Returns the declaration of the class that a type such as `ui.Image?` names in a library, True for a typedef of a function type, or None when Flutter and the Dart SDK lack it."""
        prefix, _, name = type_name.split('<')[0].removesuffix('?').rpartition('.')
        declared, declaring_library = self.resolve(library, name, prefix or None)
        return self.resolve_type(declaring_library, declared) if isinstance(declared, str) else declared

    def class_named(self, library: Library, type_name: str) -> Declaration | None:
        declared = self.resolve_type(library, type_name)
        return declared if isinstance(declared, Declaration) else None

    def layers(self, declaration: Declaration) -> list[Declaration] | None:
        """Returns the classes and mixins that an object's fields come from, the superclass first, or nothing when one isn't known completely."""
        if not declaration.is_fully_parsed:
            return None
        layers = []
        if declaration.superclass and declaration.superclass != 'Object':
            superclass = self.class_named(declaration.library, declaration.superclass)
            above = self.layers(superclass) if superclass is not None else None
            if above is None:
                return None
            layers += above
        for mixin in declaration.mixins:
            mixed_in = self.class_named(declaration.library, mixin)
            if mixed_in is None or not mixed_in.is_fully_parsed:
                return None
            layers.append(mixed_in)
        return layers + [declaration]

    def supertypes(self, declaration: Declaration) -> list[Declaration]:
        """Returns the declaration and everything that it extends, mixes in or implements."""
        found = [declaration]
        for current in found:
            for name in [current.superclass, *current.mixins, *current.interfaces]:
                supertype = self.class_named(current.library, name) if name else None
                if supertype is not None and not any(supertype is known for known in found):
                    found.append(supertype)
        return found

    def fields(self, declaration: Declaration) -> list[tuple[Declaration, Field]]:
        return [(layer, declared) for layer in self.layers(declaration) or [] for declared in layer.fields if not layer.library.is_dropped(declared)]

    def is_never_null(self, library: Library, type_name: str) -> bool:
        # Typedefs and type parameters can stand for nullable types.
        return self.class_named(library, type_name) is not None and not type_name.endswith('?')

    def is_type_of_functions(self, library: Library, type_name: str) -> bool:
        return is_function_type(type_name) or self.resolve_type(library, type_name) is True

    def constructor_of_super(self, declaration: Declaration, constructor: Constructor) -> tuple[Declaration, Constructor] | None:
        superclass = self.class_named(declaration.library, declaration.superclass) if declaration.superclass else None
        if superclass is None or (constructor.super_name.startswith('_') and superclass.library is not declaration.library):
            return None
        found = superclass.constructor_named(constructor.super_name)
        return (superclass, found) if found is not None else None

    def parameter_passed_on(self, declaration: Declaration, constructor: Constructor, parameter: Parameter) -> tuple[Declaration, Constructor, Parameter] | None:
        """Returns the superclass's constructor and its parameter that a `super.` parameter stands for."""
        above = self.constructor_of_super(declaration, constructor)
        if above is None:
            return None
        if parameter.is_named:
            candidates = [candidate for candidate in above[1].parameters if candidate.is_named and candidate.name == parameter.name]
        else:
            index = [candidate.name for candidate in constructor.parameters if candidate.target == 'super' and not candidate.is_named].index(parameter.name)
            candidates = [candidate for candidate in above[1].parameters if not candidate.is_named][index:]
        return (*above, candidates[0]) if candidates else None

    def library_and_type_of_parameter(self, declaration: Declaration, constructor: Constructor, parameter: Parameter) -> tuple[Library, str]:
        """Returns the library in which the type's names have their meaning, and the type, which is empty for an untyped parameter."""
        if parameter.type:
            return declaration.library, parameter.type
        if parameter.target == 'this':
            return declaration.library, next((declared.type for declared in declaration.fields if declared.name == parameter.name), '')
        if parameter.target == 'super':
            passed_on = self.parameter_passed_on(declaration, constructor, parameter)
            return self.library_and_type_of_parameter(*passed_on) if passed_on else (declaration.library, '')
        return declaration.library, ''

    def type_of_parameter(self, declaration: Declaration, constructor: Constructor, parameter: Parameter) -> str:
        return self.library_and_type_of_parameter(declaration, constructor, parameter)[1]

    def fields_reached(self, library: Library, declaration: Declaration | None, destinations: set[tuple[str, str | int]]) -> frozenset[tuple[str, str]] | None:
        """Returns the fields that a value with these destinations ends up in, by the object's class, which is empty for `this`, or None when unknown."""
        reached = set()
        for callee, target in destinations:
            first_name, _, names_after = callee.partition('.')
            class_name, _, name = callee.rpartition('.')
            class_of_object = ''
            is_setter = callee == '' and declaration and any(function.accessor == 'set' and function.name == target for cls in self.layers(declaration) or [declaration] for function in cls.functions)
            if callee == '?' or is_setter:
                return None
            if callee == '':
                reached.add(('', target))
                continue
            if first_name in ('super', 'this'):
                owner = declaration if first_name == 'this' else self.class_named(library, declaration.superclass)
                name = names_after
            elif owner := self.class_named(library, callee):
                name = ''
                class_of_object = owner.name
            elif owner := self.class_named(library, class_name):
                class_of_object = owner.name
            elif not class_name and declaration and any(function.name == name for function in declaration.functions):
                owner = declaration
            if name.startswith('_') and owner and owner.library is not library:
                return None
            further = self.fields_set_by(owner.library.uri if owner else library.uri, owner.name if owner else '', name, target)
            if further is None:
                return None
            reached |= {(cls or class_of_object, field_name) for cls, field_name in further}
        return frozenset(reached)

    def fields_set_by(self, uri: str, class_name: str, name: str, argument: str | int) -> frozenset[tuple[str, str]] | None:
        key = (uri, class_name, name, argument)
        if key not in self.known_fields_set_by:
            # A function that calls itself finds this.
            self.known_fields_set_by[key] = None
            self.known_fields_set_by[key] = self.find_fields_set_by(*key)
        return self.known_fields_set_by[key]

    def find_fields_set_by(self, uri: str, class_name: str, name: str, argument: str | int) -> frozenset[tuple[str, str]] | None:
        library = self.library(uri)
        declaration = library.declarations[class_name] if class_name else None
        called = (declaration.creator_named(name) if declaration else None) \
            or next((function for function in (declaration or library).functions if function.name == name and (function.is_static or declaration is None)), None)
        if called is None or (isinstance(called, Constructor) and called.is_external):
            return None
        positional = [parameter.name for parameter in called.parameters if not parameter.is_named]
        # A call passes a parameter such as `{this._reviver}` as `reviver:`.
        parameter = positional[argument] if isinstance(argument, int) else argument if argument in called.destinations else '_' + argument
        reached = self.fields_reached(library, declaration, called.destinations[parameter])
        # The fields without a class are local variables of a function.
        return frozenset(field for field in reached if field[0]) if reached is not None and isinstance(called, Function) else reached

    def default_of(self, declaration: Declaration, constructor: Constructor, parameter: Parameter):
        declared_type = self.type_of_parameter(declaration, constructor, parameter)
        if parameter.default is not None:
            return as_declared(self.evaluate(parameter.default, Scope(declaration.library, declaration), declared_type), declared_type)
        if parameter.target == 'super':
            passed_on = self.parameter_passed_on(declaration, constructor, parameter)
            return self.default_of(*passed_on) if passed_on else UNKNOWN
        return None

    def construct(self, declaration: Declaration, constructor: Constructor, positional: list, named: dict) -> dict | None:
        """Returns the values that the fields have before the body runs, by their class and name, or nothing when the source doesn't show them."""
        if constructor.is_external:
            return None
        if declaration.is_mixin_alias:
            positional_parameters = [p for p in constructor.parameters if not p.is_named]
            named_parameters = {p.name.removeprefix('_'): p for p in constructor.parameters if p.is_named}
            if (len(positional) > len(positional_parameters)
                    or any(p.is_required for p in positional_parameters[len(positional):])
                    or named.keys() - named_parameters.keys()
                    or any(p.is_required and key not in named for key, p in named_parameters.items())):
                return None
        variables = {}
        above_positional, above_named = [], {}
        values = {}
        remaining = list(positional)
        for parameter in constructor.parameters:
            declared_type = self.type_of_parameter(declaration, constructor, parameter)
            if parameter.is_named and parameter.name.removeprefix('_') in named:
                value = named[parameter.name.removeprefix('_')]
            elif not parameter.is_named and remaining:
                value = remaining.pop(0)
            else:
                value = self.default_of(declaration, constructor, parameter)
            value = as_declared(value, declared_type)
            variables[parameter.name] = value
            if parameter.target == 'this':
                values[(declaration.name, parameter.name)] = value
            elif parameter.target == 'super' and parameter.is_named:
                above_named[parameter.name.removeprefix('_')] = value
            elif parameter.target == 'super':
                above_positional.append(value)
        scope = Scope(declaration.library, declaration, variables)
        evaluate_all = lambda arguments: ([self.evaluate(value, scope) for value in arguments[0]], {name: self.evaluate(value, scope) for name, value in arguments[1].items()})
        if constructor.redirect_name is not None:
            target = declaration.constructor_named(constructor.redirect_name)
            return self.construct(declaration, target, *evaluate_all(constructor.redirect_arguments)) if target is not None else None
        for declared in declaration.fields:
            if declared.name in constructor.fields or (declared.value is not None and (declaration.name, declared.name) not in values):
                expression = constructor.fields.get(declared.name, declared.value)
                values[(declaration.name, declared.name)] = as_declared(self.evaluate(expression, scope, declared.type), declared.type)
        for mixin in declaration.mixins:
            mixed_in = self.class_named(declaration.library, mixin)
            for declared in mixed_in.fields if mixed_in is not None else []:
                values[(mixed_in.name, declared.name)] = as_declared(self.evaluate(declared.value, Scope(mixed_in.library, mixed_in), declared.type), declared.type) if declared.value is not None else None
        if not declaration.superclass or declaration.superclass == 'Object':
            return values
        above = self.constructor_of_super(declaration, constructor)
        if above is None:
            return None
        super_positional, super_named = evaluate_all(constructor.super_arguments)
        above_values = self.construct(*above, super_positional + above_positional, super_named | above_named)
        return above_values | values if above_values is not None else None

    def instance(self, declaration: Declaration, constructor_name: str, positional: list, named: dict):
        constructor = declaration.constructor_named(constructor_name)
        values = self.construct(declaration, constructor, positional, named) if constructor is not None and self.layers(declaration) else None
        if values is None:
            return UNKNOWN
        return Instance(declaration, tuple(values.get((layer.name, declared.name)) for layer, declared in self.fields(declaration)))

    def instance_passing(self, declaration: Declaration, constructor: Constructor, values: dict[str, object]):
        """Returns what the constructor creates when a call passes only the given values, by parameter name."""
        passed = [parameter for parameter in constructor.parameters if parameter.name in values]
        return self.instance(declaration, constructor.name, [values[parameter.name] for parameter in passed if not parameter.is_named],
                             {parameter.name.removeprefix('_'): values[parameter.name] for parameter in passed if parameter.is_named})

    def constant_of(self, library: Library, declaration: Declaration | None, name: str):
        declared = (declaration or library).constants.get(name)
        if declared is not None and declared.value is not None:
            return as_declared(self.evaluate(declared.value, Scope(library, declaration), declared.type), declared.type)
        if declaration is not None and name in declaration.enum_values:
            return EnumValue(declaration.name, name)
        if declaration is not None and name in declaration.static_fields:
            return StaticMember(library.uri, declaration.name, name)
        if any(function.name == name and not function.accessor and (declaration is None or function.is_static) for function in (declaration or library).functions):
            return TearOff(f'{declaration.name}.{name}' if declaration is not None else name)
        return UNKNOWN

    def value_of(self, name: str, declared, library: Library | None):
        return declared if isinstance(declared, Declaration) else self.constant_of(library, None, name) if declared is not None else UNKNOWN

    def evaluate(self, expression: tuple, scope: Scope, declared_type: str = ''):
        """Returns the value of a constant expression, or UNKNOWN."""
        kind = expression[0]
        if kind == 'value':
            return expression[1]
        if kind == 'name':
            name = expression[1]
            if scope.arguments is not None and name in scope.arguments:
                return scope.arguments[name]
            if scope.declaration is not None:
                value = self.constant_of(scope.library, scope.declaration, name)
                if value is not UNKNOWN:
                    return value
            declared, library = self.resolve(scope.library, name)
            return self.value_of(name, declared, library)
        if kind == 'shorthand':
            declaration = self.class_named(scope.library, declared_type) if declared_type else None
            return self.constant_of(declaration.library, declaration, expression[1]) if declaration is not None else UNKNOWN
        if kind == 'member':
            return self.member(expression, scope)
        if kind == 'call':
            return self.call(expression, scope, declared_type)
        if kind == 'list':
            elements = tuple(self.evaluate(element, scope) for element in expression[1])
            return UNKNOWN if UNKNOWN in elements else elements
        if kind == 'conditional':
            condition = self.evaluate(expression[1], scope)
            return self.evaluate(expression[2 if condition else 3], scope, declared_type) if type(condition) is bool else UNKNOWN
        if kind == 'unary':
            return self.operate(expression[1], self.evaluate(expression[2], scope))
        if kind == 'binary':
            left = self.evaluate(expression[2], scope, declared_type)
            right = self.evaluate(expression[3], scope, declared_type)
            if expression[1] != '??':
                return self.operate(expression[1], left, right)
            if isinstance(left, Argument):
                return Argument(left.parameter, right) if left.fallback is None else UNKNOWN
            if isinstance(left, (StaticMember, Call)):
                return UNKNOWN
            return right if left is None else left
        return UNKNOWN

    def member(self, expression: tuple, scope: Scope):
        _, owner, name = expression
        if owner == ('name', 'double') and name in DOUBLE_CONSTANTS:
            return DOUBLE_CONSTANTS[name]
        if owner[0] == 'name' and any(directive.prefix == owner[1] for directive in scope.library.imports):
            declared, library = self.resolve(scope.library, name, owner[1])
            return self.value_of(name, declared, library)
        value = self.evaluate(owner, scope)
        if isinstance(value, Declaration):
            return self.constant_of(value.library, value, name)
        if isinstance(value, Instance):
            return next((held for (_, declared), held in zip(self.fields(value.declaration), value.values) if declared.name == name), UNKNOWN)
        return UNKNOWN

    def call(self, expression: tuple, scope: Scope, declared_type: str):
        _, callee, positional, named = expression
        arguments = [self.evaluate(value, scope) for value in positional]
        if function := self.static_function(callee, scope):
            return Call(function, tuple(arguments)) if len(arguments) <= 1 and not named and UNKNOWN not in arguments else UNKNOWN
        constructor_name = ''
        if callee[0] == 'shorthand':
            declaration, constructor_name = self.class_named(scope.library, declared_type), callee[1]
        else:
            declaration = self.evaluate(callee, scope)
            if not isinstance(declaration, Declaration) and callee[0] == 'member':
                declaration, constructor_name = self.evaluate(callee[1], scope), callee[2]
        if not isinstance(declaration, Declaration) or (constructor_name.startswith('_') and declaration.library is not scope.library):
            return UNKNOWN
        return self.instance(declaration, constructor_name, arguments, {name: self.evaluate(value, scope) for name, value in named.items()})

    def static_function(self, callee: tuple, scope: Scope) -> StaticMember | None:
        if callee[0] == 'name' and scope.declaration is not None and any(function.name == callee[1] and function.is_static for function in scope.declaration.functions):
            return StaticMember(scope.library.uri, scope.declaration.name, callee[1])
        if callee[0] == 'name' and any(function.name == callee[1] for function in scope.library.functions):
            return StaticMember(scope.library.uri, '', callee[1])
        owner = self.evaluate(callee[1], scope) if callee[0] == 'member' else None
        if isinstance(owner, Declaration) and any(function.name == callee[2] and function.is_static for function in owner.functions):
            return StaticMember(owner.library.uri, owner.name, callee[2])
        return None

    @staticmethod
    def operate(symbol: str, *operands):
        for value, other in (operands, operands[::-1]) if symbol == '+' else ():
            if isinstance(value, Argument) and value.type == 'int' and value.fallback is None and type(other) is int and other == 0:
                return value
        if len(operands) == 2 and type(operands[1]) is int:
            if isinstance(operands[0], Argument) and operands[0].type == 'int' and operands[0].fallback is None:
                return Calculation(operands[0].parameter, ((symbol, operands[1]),))
            if isinstance(operands[0], Calculation):
                return Calculation(operands[0].parameter, (*operands[0].operations, (symbol, operands[1])))
        if symbol == '==' and operands == (None, None):
            return True
        if any(type(operand) not in (int, float) for operand in operands):
            if symbol == '!' and type(operands[0]) is bool:
                return not operands[0]
            return UNKNOWN
        if symbol == '-' and len(operands) == 1:
            return -operands[0]
        if symbol not in OPERATIONS or (symbol == '/' and operands[1] == 0):
            return UNKNOWN
        return OPERATIONS[symbol](*operands)


def constructor_lines(source: DartSource, declaration: Declaration, constructor: Constructor, passed: list[Parameter]) -> list[tuple]:
    """Returns the lines for calls that pass only the given parameters, or none when the source doesn't show what the constructor creates."""
    names = {parameter.name: parameter.name.removeprefix('_') if parameter.is_named else parameter.name for parameter in passed}
    arguments = {parameter.name: Argument(names[parameter.name], type=source.type_of_parameter(declaration, constructor, parameter)) for parameter in passed}
    created = source.instance_passing(declaration, constructor, arguments)
    if created is UNKNOWN:
        return []
    lines = [('constructor', constructor.name, 'const' if constructor.is_const else '', '' if passed == constructor.parameters else 'some')]
    fallbacks = {}
    for value in created.values:
        if isinstance(value, Argument) and Argument(value.parameter) not in created.values:
            fallbacks[value.parameter] = value.fallback if fallbacks.get(value.parameter, value.fallback) == value.fallback else UNKNOWN
    for parameter in passed:
        default = fallbacks.get(names[parameter.name], source.default_of(declaration, constructor, parameter))
        lines.append(('parameter', names[parameter.name], 'named' if parameter.is_named else 'positional', 'required' if parameter.is_required else '',
                      '' if isinstance(default, Argument) else text_of(default)))
    return lines + [('value', text_of(value)) for value in created.values]


def method_lines(source: DartSource, name: str, returned_type: str, modifier: str, has_fixed_parameters: bool, parameters: list[tuple[Parameter, Library, str]], used_names: set[str], fields_reached: dict[str, frozenset[tuple[str, str]] | None]) -> list[tuple]:
    used = [parameter for parameter, _, _ in parameters if parameter.name in used_names]
    lines = [('method', name, returned_type, modifier, 'fixed' if has_fixed_parameters else '', str(sum(parameter.is_required for parameter in used)), str(len(used)))]
    for parameter, library, declared_type in parameters:
        is_function = source.is_type_of_functions(library, declared_type)
        cls = source.class_named(library, declared_type) if not is_function else None
        lines.append(('argument', parameter.name.removeprefix('_') if parameter.is_named else parameter.name, declared_type, 'object' if source.is_never_null(library, declared_type) else '',
                      'function' if is_function else '', 'named' if parameter.is_named else '', cls.library.uri if cls else '', cls.name if cls else '',
                      'unknown' if (fields := fields_reached.get(parameter.name)) is None else ' '.join(sorted(f'{class_name}.{field}' for class_name, field in fields))))
    return lines


def function_lines(source: DartSource, library: Library, functions: list[Function], declaration: Declaration | None = None) -> list[tuple]:
    lines = []
    for function in functions:
        has_fixed_parameters = not function.is_generic and all(parameter.is_required and not parameter.is_named for parameter in function.parameters)
        parameters = [(parameter, library, parameter.type) for parameter in function.parameters]
        fields_reached = {name: source.fields_reached(library, declaration, destinations) for name, destinations in function.destinations.items()}
        lines += method_lines(source, function.name + ('=' if function.accessor == 'set' else ''), function.type, 'static' if function.is_static else 'abstract' if function.is_abstract else '', has_fixed_parameters, parameters, function.used_names, fields_reached)
    return lines


def public_members(library: Library) -> dict[str, list[tuple[str, str, str, str, int]]]:
    """Returns, by class, the static members that a single public one only forwards to, such as `('_of', 'MediaQuery', 'of', '', 1)` of MediaQuery."""
    members = collections.defaultdict(list)
    for declaration in library.declarations.values():
        for function in declaration.functions:
            expression = function.returned_expression
            if expression is None or declaration.name.startswith('_') or function.name.startswith('_') or not function.is_static or function.is_generic:
                continue
            is_call = expression[0] == 'call'
            used, positional, named = expression[1:] if is_call else (expression, [], {})
            if named or [('name', parameter.name) for parameter in function.parameters if not parameter.is_named] != positional or any(parameter.is_named for parameter in function.parameters):
                continue
            owner, name = (declaration.name, used[1]) if used[0] == 'name' else (used[1][1], used[2]) if used[0] == 'member' and used[1][0] == 'name' else ('', '')
            declaring = library.declarations.get(owner)
            if declaring is None or not (owner.startswith('_') or name.startswith('_')):
                continue
            if any(member.name == name and member.is_static and (member.accessor == '') == is_call for member in declaring.functions) or (not is_call and name in declaring.static_fields):
                members[owner].append((name, declaration.name, function.name, function.accessor, len(positional)))
    return {owner: [member for member in found if [name for name, *_ in found].count(member[0]) == 1] for owner, found in members.items()}


def public_factories(library: Library) -> dict[str, list[tuple[str, str, str, str]]]:
    """Returns, by class, the private constructors that a public factory only calls, such as `('of', 'List', 'of', 'growable: false')` of _List."""
    factories = collections.defaultdict(list)
    for declaration in library.declarations.values():
        for factory in declaration.factories:
            returned = factory.returned_expression
            # dart/ can't import the SDK's private libraries.
            if returned is None or declaration.name.startswith('_') or factory.name.startswith('_') or library.uri.startswith('dart:_'):
                continue
            chooser = next((parameter for parameter in factory.parameters if returned[:2] == ('conditional', ('name', parameter.name))), None)
            arguments = forwarded([parameter for parameter in factory.parameters if parameter is not chooser])
            for choice, call in ((True, returned[2]), (False, returned[3])) if chooser else ((None, returned),):
                if call[0] != 'call' or call[2:] != arguments:
                    continue
                callee = call[1]
                class_name, name = (callee[1], '') if callee[0] == 'name' else (callee[1][1], callee[2]) if callee[0] == 'member' and callee[1][0] == 'name' else ('', '')
                if class_name.startswith('_') or (class_name == declaration.name and name.startswith('_')):
                    argument = '' if chooser is None or chooser.default == ('value', choice) else f'{chooser.name}: {str(choice).lower()}'
                    factories[class_name].append((name, declaration.name, factory.name, argument))
    return factories


def public_constants(source: DartSource, library: Library) -> dict[str, dict[str, tuple[str, str]]]:
    """Returns the first public constant and its declaring class for each object of a class that is private or has a private constructor."""
    constants = collections.defaultdict(dict)
    for declaration in library.declarations.values():
        for name in declaration.constants if not declaration.name.startswith('_') else ():
            value = source.constant_of(library, declaration, name)
            if name.startswith('_') or not isinstance(value, Instance) or value.declaration.library is not library:
                continue
            if value.declaration.name.startswith('_') or any(constructor.startswith('_') for constructor in value.declaration.constructors):
                constants[value.declaration.name].setdefault(text_of(value), (declaration.name, name))
    return constants


def part_lines(source: DartSource, value, depth: int = 0, field_name: str = '') -> list[tuple] | None:
    """Returns the lines for what the code of a value does, or nothing when that isn't known."""
    if isinstance(value, Argument):
        return [('part', str(depth), 'argument', value.parameter)] if value.fallback is None else None
    if constant := text_of(value):
        return [('part', str(depth), 'constant', constant)]
    if isinstance(value, StaticMember):
        return [('part', str(depth), 'static field', value.library, value.class_name, value.name)]
    if isinstance(value, Operation):
        line, parts = ('part', str(depth), 'operation', value.symbol), value.operands
        field_names = [''] * len(parts)
    elif isinstance(value, Alternatives):
        line, parts = ('part', str(depth), 'alternatives'), value.values
        field_names = [''] * len(parts)
    elif isinstance(value, NamedArgument):
        line, parts = ('part', str(depth), 'named argument', value.name), (value.value,)
        field_names = ['']
    elif isinstance(value, Call):
        line, parts = ('part', str(depth), 'call', value.function.library, value.function.class_name, value.function.name), value.arguments
        field_names = [''] * len(parts)
    elif isinstance(value, Instance):
        line, parts = ('part', str(depth), 'object', value.declaration.library.uri, value.declaration.name, field_name), value.values
        field_names = [declared.name if depth == 0 and declared.is_final and not declared.name.startswith('_') else '' for _, declared in source.fields(value.declaration)]
    else:
        return None
    lines_of_parts = [part_lines(source, part, depth + 1, name) for part, name in zip(parts, field_names)]
    return None if None in lines_of_parts else [line, *(line_of_part for lines in lines_of_parts for line_of_part in lines)]


def created_objects(source: DartSource, library: Library):
    """Yields each constructor and getter that only creates an object, with the static member that it checks to be null, such as `IOOverrides.current`."""
    for declaration in library.declarations.values():
        is_nameable = not declaration.name.startswith('_') and not library.uri.startswith('dart:_')
        this = Parameter('this', declaration.name, None, False, True, None)
        members = [('getter', function, [this]) for function in declaration.functions if function.accessor == 'get' and not function.is_static]
        members += [('constructor', constructor, constructor.parameters) for constructor in [*declaration.factories, *declaration.constructors.values()] if is_nameable]
        for kind, member, parameters in members:
            if member.name.startswith('_'):
                continue
            arguments = {parameter.name: Argument(parameter.name) for parameter in parameters}
            scope = Scope(library, declaration, arguments)
            expression, null_member = member.returned_expression, None
            if expression is not None and expression[0] == 'without override':
                _, checked, expression = expression
                null_member = source.static_function(checked, scope)
                if null_member is None:
                    continue
            if expression is not None:
                created = source.evaluate(expression, scope)
            elif declaration.constructors.get(member.name) is member and not declaration.is_abstract:
                created = source.instance_passing(declaration, member, arguments)
            else:
                continue
            if isinstance(created, Instance):
                yield declaration, kind, member, parameters, created, null_member


def inlined_parameter_line(parameter: Parameter, default) -> tuple:
    return ('inlined parameter', parameter.name, 'named' if parameter.is_named else 'positional', 'required' if parameter.is_required else '', text_of(default), 'int' if parameter.type == 'int' else '')


def inlined_member_lines(source: DartSource, library: Library) -> list[tuple]:
    """Returns the lines for the constructors and getters that use private code to create an object, such as `File(path)`, which creates a `_File`."""
    lines_of_parts = collections.defaultdict(dict)
    for declaration, kind, member, parameters, created, null_member in created_objects(source, library):
        parts = part_lines(source, created)
        if parts is None or parts[0][2] != 'object' or not any(name.startswith(('_', 'dart:_')) for part in parts if part[2] in ('object', 'call', 'static field') for name in part[3:]):
            continue
        if not {parameter.name for parameter in parameters} <= {part[3] for part in parts if part[2] == 'argument'}:
            continue
        lines = [('inlined', kind, library.uri, declaration.name, member.name, *((null_member.library, null_member.class_name, null_member.name) if null_member else ('', '', '')))]
        for parameter in parameters:
            default = source.default_of(declaration, member, parameter) if kind == 'constructor' else None
            lines.append(inlined_parameter_line(parameter, default))
        lines_of_parts[tuple(parts)].setdefault((kind, member.name) if kind == 'getter' else (kind, declaration.name, member.name), []).extend((*lines, *parts))
    return [line for lines_of_member in lines_of_parts.values() if len(lines_of_member) == 1 for lines in lines_of_member.values() for line in lines]


def private_call_lines(private_calls: PrivateCalls, library: Library) -> list[tuple]:
    """Returns the lines for the public functions whose code ends in a private call, such as `map[key] = value`, which ends in `_set`."""
    lines = []
    for member in private_calls.members_ending_in_private_calls(library):
        effect, result = member.path.effect, member.path.result
        returned = 'result' if effect is None else 'nothing' if result is NOTHING else 'first argument' if effect.arguments[:1] == (result,) else None
        lines_of_values = [part_lines(private_calls.source, value) for value in (effect or result, *member.path.conditions)]
        if returned is None or None in lines_of_values:
            continue
        # The code around the call can use a result that the member doesn't return.
        if returned == 'nothing' and any(function.type != 'void' for _, _, function in private_calls.functions_called(effect)):
            continue
        lines.append(('inlined call', member.kind, library.uri, member.class_name, member.function.name, returned))
        for parameter in member.parameters:
            default = private_calls.source.evaluate(parameter.default, Scope(library)) if parameter.default is not None else None
            lines.append(inlined_parameter_line(parameter, default))
        root, *conditions = lines_of_values
        lines += root
        for condition in conditions:
            lines += [('condition',), *condition]
    return lines


def native_functions(library: Library) -> list[tuple[str, str, str, str, str]]:
    """Returns library, native name, class, name and named parameters of each native function and factory except setters, with an empty class for top-level functions and ambiguous native names."""
    functions = [('', function.name, function) for function in library.functions if function.accessor != 'set']
    for declaration in library.declarations.values():
        functions += [(declaration.name, function.name, function) for function in declaration.functions if function.accessor != 'set']
        functions += [(declaration.name, factory.name or declaration.name, factory) for factory in declaration.factories]
    classes_of_native = collections.defaultdict(set)
    for class_name, _, function in functions:
        classes_of_native[function.native_name].add(class_name)
    return [(library.uri, function.native_name, class_name if len(classes_of_native[function.native_name]) == 1 else '', name,
             ' '.join(parameter.name for parameter in function.parameters if parameter.is_named)) for class_name, name, function in functions if function.native_name]


def instance_members(declaration: Declaration) -> dict[str, Function | Field]:
    """Returns the instance members by name, which ends in `=` for a setter."""
    return {function.name + ('=' if function.accessor == 'set' else ''): function for function in declaration.functions if not function.is_static} \
        | {name: declared for declared in declaration.fields for name in (declared.name, declared.name + '=')}


def kind_of_result(type_name: str) -> str:
    name = type_name.split('<')[0].removesuffix('?')
    return name if name == 'bool' else 'maybe bool' if name in ('', 'dynamic', 'Object', 'FutureOr') else ''


def only_throws(declaration: Declaration, member: Function | Field) -> bool:
    throwing = {'throw'} | {function.name for function in declaration.functions if function.type == 'Never'}
    return isinstance(member, Function) and bool(member.used_names & throwing) and not member.used_names & {'return', 'if', 'for', 'while', 'switch', 'try', 'this'}


def dispatched_member_lines(source: DartSource) -> dict[tuple[str, str], list[tuple]]:
    """Returns the lines about supertypes, layers and instance members, by library and class of the Dart SDK."""
    declarations = [declaration for library in source.all_libraries() if library.uri.startswith('dart:') for declaration in library.declarations.values() if declaration.is_fully_parsed]
    members = {(declaration.library.uri, declaration.name): instance_members(declaration) for declaration in declarations}
    selectors = {}

    def selector_of(member: tuple[str, str, str]) -> tuple[str, str, str]:
        while selectors.get(member, member) != member:
            member = selectors[member]
        return member

    supertypes = {(declaration.library.uri, declaration.name): [(supertype.library.uri, supertype.name) for supertype in source.supertypes(declaration) if (supertype.library.uri, supertype.name) in members] for declaration in declarations}
    for classes in supertypes.values():
        furthest = {name: cls for cls in classes for name in members[cls]}
        for cls in classes:
            for name in members[cls]:
                selectors[selector_of((*cls, name))] = selector_of((*furthest[name], name))
    lines = {}
    for declaration in declarations:
        cls = (declaration.library.uri, declaration.name)
        lines[cls] = [('supertype', *supertype) for supertype in supertypes[cls]]
        lines[cls] += [('layer', layer.library.uri, layer.name) for layer in source.layers(declaration) or []]
        for name, member in members[cls].items():
            if name in members['dart:core', 'Object']:
                continue
            uri, class_name, _ = selector_of((*cls, name))
            is_getter = not name.endswith('=') and (isinstance(member, Field) or member.accessor == 'get')
            is_generic = isinstance(member, Function) and member.is_generic
            body = 'none' if isinstance(member, Function) and member.is_abstract else 'throws' if only_throws(declaration, member) else ''
            lines[cls].append(('member', name, 'getter' if is_getter else '', 'generic' if is_generic else '', f'{class_name}.{name} of {uri}', body, kind_of_result(member.type)))
    return lines


def source_classes(sdk_lib_dir: str, flutter_dir: str | None) -> list[tuple]:
    """Returns the lines that readSourceClasses in SourceClasses.cpp reads, which describe the classes of the source of the Dart SDK and Flutter."""
    source = DartSource(sdk_lib_dir, flutter_dir)
    lines = []
    dispatched_members = dispatched_member_lines(source)
    private_calls = PrivateCalls(source)
    for library in source.all_libraries():
        lines.append(('names', library.uri, ' '.join(sorted(library.names))))
        lines += [('native', *function) for function in native_functions(library)]
        lines += [('class', library.uri, ''), *function_lines(source, library, library.functions)]
        lines += inlined_member_lines(source, library)
        if library.uri.startswith('dart:'):
            lines += private_call_lines(private_calls, library)
        public_members_of_class = public_members(library)
        public_factories_of_class = public_factories(library)
        public_constants_of_class = public_constants(source, library)
        for declaration in library.declarations.values():
            if not declaration.is_fully_parsed:
                continue
            lines += [('class', library.uri, declaration.name), *dispatched_members.get((library.uri, declaration.name), [])]
            # RenderObject declares `parent` before `semanticsParent`, which returns the same field.
            getters = {function.returned_variable: function for function in reversed(declaration.functions) if function.accessor == 'get' and function.returned_variable is not None}
            for declared in (kept for kept in declaration.fields if not library.is_dropped(kept)):
                lines.append(('field', declared.name, declared.type, 'object' if not declared.is_late and source.is_never_null(library, declared.type) else '',
                              'function' if source.is_type_of_functions(library, declared.type) else ''))
            field_names = {declared.name for layer in source.layers(declaration) or [declaration] for declared in layer.fields}
            private_getters = {function.name for function in declaration.functions if function.accessor == 'get' and function.name.startswith('_')}
            private_getters = {name for name in private_getters & getters.keys() if not getters[name].name.startswith('_') and not getters[name].returns_with_null_check}
            for name in sorted(private_getters | field_names & getters.keys()):
                lines.append(('getter', name, getters[name].name, 'null check' if getters[name].returns_with_null_check else ''))
            lines += [('getter with fallback', function.variable_with_fallback[0], function.name, function.variable_with_fallback[1]) for function in declaration.functions
                      if function.accessor == 'get' and function.variable_with_fallback is not None and function.variable_with_fallback[0] in field_names]
            lines += [('not null getter', function.variable_tested_for_null, function.name) for function in declaration.functions
                      if function.accessor == 'get' and function.variable_tested_for_null is not None and not function.name.startswith('_')]
            lines += function_lines(source, library, declaration.functions, declaration)
            lines += [('public', name, class_name, public_name, accessor, str(count)) for name, class_name, public_name, accessor, count in public_members_of_class.get(declaration.name, [])]
            if (library.uri, declaration.name) == ('dart:core', 'DateTime'):
                lines.append(('public', '_getCurrentMicros', 'DateTime', 'now().microsecondsSinceEpoch', 'get', '0'))
            lines += [('public factory', *factory) for factory in public_factories_of_class.get(declaration.name, [])]
            # `List.of` runs one of these, depending on the class of the iterable.
            if (library.uri, declaration.name) == ('dart:core', '_GrowableList'):
                lines += [('public factory', name, 'List', 'of', '') for name in ('_ofArray', '_ofGrowableList', '_ofEfficientLengthIterable', '_ofOther')]
            lines += [('public constant', text, *constant) for text, constant in public_constants_of_class.get(declaration.name, {}).items() if text]
            for constructor in [*declaration.constructors.values(), *declaration.factories]:
                parameters = [(parameter, *source.library_and_type_of_parameter(declaration, constructor, parameter)) for parameter in constructor.parameters]
                fields_reached = {name: source.fields_reached(library, declaration, destinations) for name, destinations in constructor.destinations.items()}
                lines += method_lines(source, declaration.name + ('.' + constructor.name if constructor.name else ''), '', '', False, parameters, constructor.used_names, fields_reached)
            types = [declared.type for declared in declaration.fields] + [method.type for method in declaration.functions] \
                + [parameter.type for method in declaration.functions for parameter in method.parameters]
            for name in sorted({name for declared_type in types for name in re.findall(r'\w+', declared_type)}):
                declared, declaring_library = source.resolve(library, name)
                lines.append(('type', name, declaring_library.uri if isinstance(declared, Declaration) else ''))
            if declaration.kind != 'class' or not source.layers(declaration):
                continue
            names_called_by_public_factories = {name for name, *_ in public_factories_of_class.get(declaration.name, [])}
            for constructor in declaration.constructors.values():
                if constructor.name.startswith('_') and constructor.name not in names_called_by_public_factories:
                    continue
                lines_of_constructor = constructor_lines(source, declaration, constructor, constructor.parameters)
                lines += lines_of_constructor
                if ('value', '') in lines_of_constructor:
                    used_in_calculations = [optional for optional in constructor.parameters if optional.is_named and not optional.is_required
                                            and ('value', '') in constructor_lines(source, declaration, constructor, [parameter for parameter in constructor.parameters if parameter.is_required or parameter is optional])]
                    lines_without_calculations = constructor_lines(source, declaration, constructor, [parameter for parameter in constructor.parameters if parameter not in used_in_calculations])
                    lines += lines_without_calculations if ('value', '') not in lines_without_calculations else []
    return lines


def write_source_classes(path: str, sdk_lib_dir: str, flutter_dir: str | None) -> None:
    with tempfile.TemporaryDirectory(dir=os.path.dirname(path)) as temporary_dir:
        temporary_path = os.path.join(temporary_dir, 'classes.txt')
        with open(temporary_path, 'w', encoding='utf-8') as f:
            f.writelines('\t'.join(line) + '\n' for line in source_classes(sdk_lib_dir, flutter_dir))
        os.replace(temporary_path, path)


def source_classes_file(flutter_commits: list[str] | None, dart_info: DartLibInfo, directory: str) -> str | None:
    """Returns the path of a file with the lines of source_classes, or nothing when the source of the Dart SDK can't be downloaded."""
    version = hashlib.sha256()
    for path in (__file__, dart_declarations.__file__, private_calls.__file__, source_values.__file__):
        with open(path, 'rb') as f:
            version.update(f.read())
    path_of = {commit: os.path.join(directory, f'flutter-{commit}_{version.hexdigest()[:8]}.txt') for commit in flutter_commits or []}
    path_without_flutter = os.path.join(directory, f'dart-{dart_info.version}_{version.hexdigest()[:8]}.txt')
    for path in path_of.values() if flutter_commits is not None else [path_without_flutter]:
        if os.path.exists(path):
            return path
    try:
        sdk_lib_dir = checkout_sdk_lib(dart_info)
    except subprocess.CalledProcessError:
        print("Without the Dart SDK's source, dart/ has names such as field_c")
        return None
    for commit, path in path_of.items():
        if flutter_dir := checkout_flutter(commit):
            write_source_classes(path, sdk_lib_dir, flutter_dir)
            return path
    if flutter_commits is not None:
        print("Without Flutter's source, dart/ has names such as field_c")
    if not os.path.exists(path_without_flutter):
        write_source_classes(path_without_flutter, sdk_lib_dir, None)
    return path_without_flutter
