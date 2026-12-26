"""Finds the public factory constructors of the Dart SDK that are the same as a private constructor, because they only pass it their own parameters,
such as `RegExp(...)`, which returns `_RegExp(...)`, so that blutter can write the public constructor where the compiler inlined it."""
from __future__ import annotations

import json
import os
import re

FACTORY = re.compile(r'\bfactory\s+([A-Z]\w*)(\.\w+)?\s*\(')
REDIRECT = re.compile(r'\s*=\s*(_\w+)\s*(<[^;]*>)?\s*(\.\w+)?\s*;')
PRIVATE_CALL = re.compile(r'\s*(?:new\s+)?(_\w+)\s*(<[^(;]*>)?\s*(\.\w+)?\s*\(')
CHOICE = re.compile(r'\s*=>\s*(\w+)\s*\?')


def closing_bracket(text: str, start: int) -> int:
    depth = 0
    for i in range(start, len(text)):
        if text[i] in '([{<':
            depth += 1
        elif text[i] in ')]}>':
            depth -= 1
            if depth == 0:
                return i
    raise ValueError(f'No closing bracket for the one at {start}')


def parameter_names(params: str) -> tuple[list[str], list[str]]:
    positional, named = [], []
    depth = 0
    current = ''
    kind = positional
    for ch in params[1:-1] + ',':
        if depth == 0 and ch in '[]{}':
            if ch == '{':
                kind = named
            continue
        if ch in '(<[{':
            depth += 1
        elif ch in ')>]}':
            depth -= 1
        if ch == ',' and depth == 0:
            declaration = current.split('=')[0].strip()
            if declaration:
                kind.append(re.findall(r'\w+', re.sub(r'(?<=\w)\([^()]*\)\??$', '', declaration))[-1])
            current = ''
        else:
            current += ch
    return positional, named


def forwards_parameters(params: str, arguments: str, chosen_by: str | None) -> bool:
    positional, named = parameter_names(params)
    expected = positional + [f'{name}: {name}' for name in named if name != chosen_by]
    passed = [argument.strip() for argument in arguments[1:-1].split(',') if argument.strip()]
    return passed == expected


def type_parameters(source: str, class_name: str, before: int) -> str:
    """Returns the type parameters of the declaration of the class that a factory at the offset is in, without their bounds, such as `<T>` for Completer."""
    declarations = list(re.finditer(rf'\bclass\s+{class_name}\b\s*(<[^{{]*?>)?\s*(?:extends|implements|with|\{{)', source[:before]))
    if not declarations or declarations[-1].group(1) is None:
        return ''
    return '<' + ', '.join(re.findall(r'(?:^|,)\s*(\w+)', declarations[-1].group(1)[1:-1])) + '>'


def private_constructors(params: str, body: str) -> list[tuple[re.Match, str]]:
    """Returns the private constructors that a factory only passes its parameters to, each with the argument that chooses it, such as `growable: false`."""
    if redirect := REDIRECT.match(body):
        return [(redirect, '')]
    choice = CHOICE.match(body)
    chosen_by = choice.group(1) if choice else None
    default = re.search(rf'\bbool\s+{chosen_by}\s*=\s*(true|false)\b', params) if choice else None
    start = re.match(r'\s*(?:=>|\{\s*return\b)', body) if choice is None else choice if default else None
    if start is None:
        return []
    constructors = []
    position = start.end()
    for value, end in (('true', ':'), ('false', ';')) if choice else (('', ';'),):
        call = PRIVATE_CALL.match(body, position)
        if call is None:
            return []
        arguments_end = closing_bracket(body, call.end() - 1) + 1
        if not body[arguments_end:].lstrip().startswith(end):
            return []
        position = body.index(end, arguments_end) + 1
        if forwards_parameters(params, body[call.end() - 1:arguments_end], chosen_by):
            constructors.append((call, f'{chosen_by}: {value}' if choice and value != default.group(1) else ''))
    return constructors


def forwarding_factories(source: str) -> dict[str, tuple[str, str]]:
    """Maps private constructors to the public factory that only passes them its parameters, with the argument that chooses them: `_List.of` to `List.of` and `growable: false`."""
    factories = {}
    for match in FACTORY.finditer(source):
        class_name, constructor_name = match.group(1), match.group(2) or ''
        if constructor_name.startswith('._'):
            continue
        params_end = closing_bracket(source, match.end() - 1) + 1
        for private, added_argument in private_constructors(source[match.end() - 1:params_end], source[params_end:params_end + 2000]):
            private_class, types, private_constructor = private.groups()
            if types is None or re.sub(r'\s', '', types) == re.sub(r'\s', '', type_parameters(source, class_name, match.start())):
                factories[private_class + (private_constructor or '')] = class_name + constructor_name, added_argument
    return factories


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


def sdk_forwarding_factories(sdk_lib_dir: str) -> list[tuple[str, str, str, str]]:
    """Returns the library, private constructor, public factory and added argument of each, such as `('dart:core', '_List.of', 'List.of', 'growable: false')`."""
    factories = []
    for library, files in vm_library_files(sdk_lib_dir).items():
        for path in files:
            with open(path, encoding='utf-8', errors='replace') as f:
                factories += [(library, private, *factory_and_argument) for private, factory_and_argument in forwarding_factories(f.read()).items()]
    return sorted(factories)
