"""Finds the public factory constructors of the Dart SDK that are the same as a private constructor, because they only pass it their own parameters,
such as `RegExp(...)`, which returns `_RegExp(...)`, so that blutter can write the public constructor where the compiler inlined it."""
import json
import os
import re

FACTORY = re.compile(r'\bfactory\s+([A-Z]\w*)(\.\w+)?\s*\(')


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
                kind.append(re.findall(r'\w+', declaration)[-1])
            current = ''
        else:
            current += ch
    return positional, named


def forwards_parameters(params: str, arguments: str) -> bool:
    positional, named = parameter_names(params)
    expected = positional + [f'{name}: {name}' for name in named]
    passed = [argument.strip() for argument in arguments[1:-1].split(',') if argument.strip()]
    return passed == expected


def type_parameters(source: str, class_name: str, before: int) -> str:
    """Returns the type parameters of the declaration of the class that a factory at the offset is in, without their bounds, such as `<T>` for Completer."""
    declarations = list(re.finditer(rf'\bclass\s+{class_name}\b\s*(<[^{{]*?>)?\s*(?:extends|implements|with|\{{)', source[:before]))
    if not declarations or declarations[-1].group(1) is None:
        return ''
    return '<' + ', '.join(re.findall(r'(?:^|,)\s*(\w+)', declarations[-1].group(1)[1:-1])) + '>'


def forwarding_factories(source: str) -> dict[str, str]:
    """Returns, for each private constructor that a factory of the Dart source is the same as, that factory, such as `RegExp` for `_RegExp`.
    The factory passes the private one its own type parameters, if any."""
    factories = {}
    for match in FACTORY.finditer(source):
        class_name, constructor_name = match.group(1), match.group(2) or ''
        if constructor_name.startswith('._'):
            continue
        params_end = closing_bracket(source, match.end() - 1)
        params = source[match.end() - 1:params_end + 1]
        rest = source[params_end + 1:params_end + 2000]
        redirect = re.match(r'\s*=\s*(_\w+)\s*(<[^;]*>)?\s*(\.\w+)?\s*;', rest)
        call = re.match(r'\s*(?:=>\s*|\{\s*return\s+)(?:new\s+)?(_\w+)\s*(<[^(;]*>)?\s*(\.\w+)?\s*\(', rest)
        if redirect:
            private_class, types, private_constructor = redirect.groups()
        elif call:
            private_class, types, private_constructor = call.groups()
            arguments_start = params_end + 1 + call.end() - 1
            arguments_end = closing_bracket(source, arguments_start)
            if not re.match(r'\s*;', source[arguments_end + 1:arguments_end + 20]) \
                    or not forwards_parameters(params, source[arguments_start:arguments_end + 1]):
                continue
        else:
            continue
        if types is not None and re.sub(r'\s', '', types) != re.sub(r'\s', '', type_parameters(source, class_name, match.start())):
            continue
        factories[private_class + (private_constructor or '')] = class_name + constructor_name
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


def sdk_forwarding_factories(sdk_lib_dir: str) -> list[tuple[str, str, str]]:
    """Returns the library, the private constructor and the public factory that is the same as it, such as `('dart:core', '_RegExp', 'RegExp')`."""
    factories = []
    for library, files in vm_library_files(sdk_lib_dir).items():
        for path in files:
            with open(path, encoding='utf-8', errors='replace') as f:
                factories += [(library, private, public) for private, public in forwarding_factories(f.read()).items()]
    return sorted(factories)
