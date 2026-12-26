"""Lists the classes of Flutter and the Dart SDK from their source, for the names of fields and parameters, which a compiled app has lost."""
from __future__ import annotations

import collections
import functools
import hashlib
import operator
import os
import re
import struct
import subprocess
import tempfile
from dataclasses import dataclass, field

import dart_declarations
import sdk_factories
from dart_declarations import Constructor, Declaration, Field, Function, Import, Library, Parameter, Parser
from dartvm_fetch_build import GIT_CMD, SDK_DIR, DartLibInfo, checkout_sdk_lib
from sdk_factories import vm_library_files

FLUTTER_GIT_URL = 'https://github.com/flutter/flutter.git'
PACKAGE_DIR = 'packages/flutter/lib'
DART_UI_DIR = 'engine/src/flutter/lib/ui'

UNKNOWN = object()
OPERATIONS = {'+': operator.add, '-': operator.sub, '*': operator.mul, '/': operator.truediv, '&': operator.and_, '|': operator.or_, '>>': operator.rshift, '<<': operator.lshift}
DART_CORE = Import('dart:core', None, None, set())
DOUBLE_CONSTANTS = {'infinity': float('inf'), 'negativeInfinity': float('-inf'), 'nan': float('nan'), 'maxFinite': 1.7976931348623157e+308}


@dataclass(frozen=True)
class Argument:
    """The value that a caller passes for a parameter of the constructor, or the fallback of `parameter ?? fallback`."""
    parameter: str
    fallback: object = None
    type: str = field(default='', compare=False)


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
class Scope:
    library: Library
    declaration: Declaration | None = None
    arguments: dict | None = None


def checkout_flutter(commit: str) -> str | None:
    """Returns the directory with Flutter's source at the commit, or nothing when it can't be downloaded."""
    # A matching Flutter checkout may already be available locally.  The command
    # line option historically called this value ``--flutter-commit``, but the
    # analysis orchestration also passes a pinned checkout path so that an
    # offline, reproducible run does not need to contact GitHub.  Treat an
    # existing checkout as the authoritative source instead of trying to use
    # the path as a Git object name.
    local_dir = os.path.abspath(os.path.expanduser(commit))
    if os.path.isdir(local_dir):
        package_dir = os.path.join(local_dir, PACKAGE_DIR)
        dart_ui = os.path.join(local_dir, DART_UI_DIR, 'ui.dart')
        if os.path.isdir(package_dir) and os.path.isfile(dart_ui):
            return local_dir
        return None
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


def flutter_cache_name(value: str) -> str:
    """Return a stable, filesystem-safe cache component for a commit or checkout path."""
    local_dir = os.path.abspath(os.path.expanduser(value))
    if os.path.isdir(local_dir):
        # A path alone is not an input identity.  A worktree can be rebased or
        # have local edits while keeping the same directory name, so hash the
        # source files that source_classes() actually parses.  This also makes
        # two equivalent checkouts share a cache safely.
        digest = hashlib.sha256()
        for relative_root in (PACKAGE_DIR, DART_UI_DIR):
            root = os.path.join(local_dir, relative_root)
            if not os.path.isdir(root):
                continue
            for directory, _, files in os.walk(root):
                for filename in sorted(files):
                    if not filename.endswith('.dart'):
                        continue
                    path = os.path.join(directory, filename)
                    relative = os.path.relpath(path, local_dir).replace(os.sep, '/')
                    digest.update(relative.encode())
                    with open(path, 'rb') as stream:
                        digest.update(stream.read())
        return 'local-' + digest.hexdigest()[:16]
    return value


def as_declared(value, declared_type: str):
    """Returns the value that a variable of the type holds, which is a double for `double elevation = 0`."""
    return float(value) if type(value) is int and declared_type in ('double', 'double?') else value


def text_of(value) -> str:
    """Returns the text by which decomplutter compares a constant with one of the app, or an empty text for a value that isn't known."""
    if isinstance(value, Argument):
        return f'argument {value.parameter}'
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
        if '' in parts or any(part.startswith('argument ') for part in parts):
            return ''
        return f'{value.declaration.name}({", ".join(parts)})' if isinstance(value, Instance) else f'[{", ".join(parts)}]'
    if value is None:
        return 'null'
    if type(value) in (bool, int):
        return str(value).lower()
    return ''


class DartSource:
    def __init__(self, sdk_lib_dir: str, flutter_dir: str | None):
        """Without the directory with Flutter's source, it has only the libraries of the Dart SDK."""
        self.sdk_files = vm_library_files(sdk_lib_dir)
        self.flutter_dir = flutter_dir
        self.libraries: dict[str, Library] = {}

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
        return self.libraries[uri]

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
        return library.declarations.get(name) or library.constants.get(name) or any(function.name == name for function in library.functions)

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

    def class_named(self, library: Library, type_name: str) -> Declaration | None:
        prefix, _, name = type_name.split('<')[0].removesuffix('?').rpartition('.')
        declared, _ = self.resolve(library, name, prefix or None)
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

    def fields(self, declaration: Declaration) -> list[tuple[Declaration, Field]]:
        return [(layer, declared) for layer in self.layers(declaration) or [] for declared in layer.fields]

    def always_holds_object(self, declaration: Declaration, declared: Field) -> bool:
        # Typedefs and type parameters can stand for nullable types.
        type_name = declared.type.split('<')[0]
        return not declared.is_late and self.class_named(declaration.library, type_name) is not None and not declared.type.endswith('?')

    def constructor_of_super(self, declaration: Declaration, constructor: Constructor) -> tuple[Declaration, Constructor] | None:
        superclass = self.class_named(declaration.library, declaration.superclass) if declaration.superclass else None
        found = superclass.constructor_named(constructor.super_name) if superclass is not None else None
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

    def type_of_parameter(self, declaration: Declaration, constructor: Constructor, parameter: Parameter) -> str:
        if parameter.type:
            return parameter.type
        if parameter.target == 'this':
            return next((declared.type for declared in declaration.fields if declared.name == parameter.name), '')
        if parameter.target == 'super':
            passed_on = self.parameter_passed_on(declaration, constructor, parameter)
            return self.type_of_parameter(*passed_on) if passed_on else ''
        return ''

    def default_of(self, declaration: Declaration, constructor: Constructor, parameter: Parameter):
        declared_type = self.type_of_parameter(declaration, constructor, parameter)
        if parameter.default is not None:
            return as_declared(self.evaluate(parameter.default, Scope(declaration.library, declaration), declared_type), declared_type)
        if parameter.target == 'super':
            passed_on = self.parameter_passed_on(declaration, constructor, parameter)
            return self.default_of(*passed_on) if passed_on else UNKNOWN
        return None

    def construct(self, declaration: Declaration, constructor: Constructor, positional: list, named: dict) -> dict | None:
        """Returns the values of the fields by their class and name, or nothing when the body of a constructor may set some."""
        if constructor.has_body:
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
                above_named[parameter.name] = value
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

    def constant_of(self, library: Library, declaration: Declaration | None, name: str):
        declared = (declaration or library).constants.get(name)
        if declared is not None and declared.value is not None:
            return as_declared(self.evaluate(declared.value, Scope(library, declaration), declared.type), declared.type)
        if declaration is not None and name in declaration.enum_values:
            return EnumValue(declaration.name, name)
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
        constructor_name = ''
        if callee[0] == 'shorthand':
            declaration, constructor_name = self.class_named(scope.library, declared_type), callee[1]
        else:
            declaration = self.evaluate(callee, scope)
            if not isinstance(declaration, Declaration) and callee[0] == 'member':
                declaration, constructor_name = self.evaluate(callee[1], scope), callee[2]
        if not isinstance(declaration, Declaration):
            return UNKNOWN
        return self.instance(declaration, constructor_name,
                             [self.evaluate(value, scope) for value in positional], {name: self.evaluate(value, scope) for name, value in named.items()})

    @staticmethod
    def operate(symbol: str, *operands):
        for value, other in (operands, operands[::-1]) if symbol == '+' else ():
            if isinstance(value, Argument) and value.type == 'int' and value.fallback is None and type(other) is int and other == 0:
                return value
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
    created = source.instance(declaration, constructor.name, [arguments[parameter.name] for parameter in passed if not parameter.is_named],
                              {names[parameter.name]: arguments[parameter.name] for parameter in passed if parameter.is_named})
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


def method_lines(name: str, returned_type: str, is_static: bool, has_fixed_parameters: bool, is_generic: bool, parameters: list[Parameter], used_names: set[str]) -> list[tuple]:
    used = [parameter for parameter in parameters if parameter.name in used_names]
    return [('method', name, returned_type, 'static' if is_static else '', 'fixed' if has_fixed_parameters else '', str(sum(parameter.is_required for parameter in used)), str(len(used)), 'generic' if is_generic else '')] \
        + [('argument', parameter.name, parameter.type, 'named' if parameter.is_named else '', 'required' if parameter.is_required else '') for parameter in parameters]


def function_lines(functions: list[Function]) -> list[tuple]:
    lines = []
    for function in functions:
        has_fixed_parameters = not function.is_generic and all(parameter.is_required and not parameter.is_named for parameter in function.parameters)
        lines += method_lines(function.name + ('=' if function.accessor == 'set' else ''), function.type, function.is_static, has_fixed_parameters, function.is_generic, function.parameters, function.used_names)
    return lines


def native_functions(library: Library) -> list[tuple[str, str, str, str]]:
    """Returns library, native name, class and name of each native function except setters, with an empty class for top-level functions and ambiguous native names."""
    functions = [('', function) for function in library.functions] + [(declaration.name, function) for declaration in library.declarations.values() for function in declaration.functions]
    classes_of_native = collections.defaultdict(set)
    for class_name, function in functions:
        classes_of_native[function.native_name].add(class_name)
    return [(library.uri, function.native_name, class_name if len(classes_of_native[function.native_name]) == 1 else '', function.name) for class_name, function in functions
            if function.native_name and function.accessor != 'set']


def source_classes(sdk_lib_dir: str, flutter_dir: str | None) -> list[tuple]:
    """Returns the lines that readSourceClasses in SourceClasses.cpp reads, which describe the classes of the source of the Dart SDK and Flutter."""
    source = DartSource(sdk_lib_dir, flutter_dir)
    lines = []
    for library in source.all_libraries():
        lines.append(('names', library.uri, ' '.join(sorted(library.names))))
        lines += [('native', *function) for function in native_functions(library)]
        lines += [('class', library.uri, ''), *function_lines(library.functions)]
        for declaration in library.declarations.values():
            if not declaration.is_fully_parsed:
                continue
            lines.append(('class', library.uri, declaration.name))
            # RenderObject declares `parent` before `semanticsParent`, which returns the same field.
            getters = {function.returned_variable: function for function in reversed(declaration.functions) if function.accessor == 'get' and function.returned_variable is not None}
            for declared in declaration.fields:
                getter = getters.get(declared.name)
                lines.append(('field', declared.name, declared.type, 'object' if source.always_holds_object(declaration, declared) else '', *((getter.name, 'null check' if getter.returns_with_null_check else '') if getter else ('', ''))))
            lines += function_lines(declaration.functions)
            for constructor in [*declaration.constructors.values(), *declaration.factories]:
                lines += method_lines(declaration.name + ('.' + constructor.name if constructor.name else ''), '', False, False, False, constructor.parameters, constructor.used_names)
            types = [declared.type for declared in declaration.fields] + [method.type for method in declaration.functions] \
                + [parameter.type for method in declaration.functions for parameter in method.parameters]
            for name in sorted({name for declared_type in types for name in re.findall(r'\w+', declared_type)}):
                declared, declaring_library = source.resolve(library, name)
                lines.append(('type', name, declaring_library.uri if isinstance(declared, Declaration) else ''))
            # Abstract Flutter classes can own fields and constructors that
            # concrete subclasses forward with `super.` parameters.  Keep
            # their constructor metadata even though the abstract class is
            # never instantiated directly.  Omitting it breaks inherited
            # field-to-parameter reconstruction for widgets such as
            # ButtonStyleButton/TextButton.
            if declaration.kind != 'class' or not source.layers(declaration):
                continue
            for constructor in declaration.constructors.values():
                if constructor.name.startswith('_'):
                    continue
                lines_of_constructor = constructor_lines(source, declaration, constructor, constructor.parameters)
                lines += lines_of_constructor
                if ('value', '') in lines_of_constructor:
                    for optional in constructor.parameters:
                        if optional.is_named and not optional.is_required:
                            lines_with_optional = constructor_lines(source, declaration, constructor, [parameter for parameter in constructor.parameters if parameter.is_required or parameter is optional])
                            lines += lines_with_optional if ('value', '') not in lines_with_optional else []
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
    for path in (__file__, dart_declarations.__file__, sdk_factories.__file__):
        with open(path, 'rb') as f:
            version.update(f.read())
    path_of = {commit: os.path.join(directory, f'flutter-{flutter_cache_name(commit)}_{version.hexdigest()[:8]}.txt') for commit in flutter_commits or []}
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
