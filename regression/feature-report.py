#!/usr/bin/env python3
# usage: feature-report.py <testapp lib/features dir> <dart/ dir of a decompiled test app> [--compare <dart/ dir>]
# Lists, for each feature file of the test app, the features that dart/ writes as Dart and those it only has as assembly.
# A feature is found as what its file's exercise function calls in its place, so this works for obfuscated builds too.
# "merged" is a feature that the compiler merged with another function of the same machine code, which the report names.
# A feature that dart/ has no function for at all is "not written".
# With --compare, prints only the features whose status differs from that in the other dart/ dir, as "other -> this".
import collections
import pathlib
import re
import sys

FUNCTION_START = re.compile(r'^(\s*)// 0x[0-9a-f]+ bytes at (0x[0-9a-f]+)$')
CALL = re.compile(r'^\s*//\s+(?:0x[0-9a-f]+: bl\s+#(?P<address>0x[0-9a-f]+)\s+; (?P<name>.*)$|.*asm\("bl #(?P<asm_address>0x[0-9a-f]+)  // (?P<asm_name>[^"]*)")')
DART_CALL = re.compile(r'^\s*(?:final \w+ = )?(?!asm\()(?:\w+\.)?(\w+)(?:<.*?>)?(?: /\*.*?\*/ )*\(')
MERGED_FEATURE_RESULT = re.compile(r'^\s*final \w+ = (?:fn_0x[0-9a-f]+ /\* same code as (.*?) \*/ .*|\w+\.(\w+));$')
DECLARED_NAME = re.compile(r'\b(?!Function\b)(\w+)(?:<[^>]*>+)?\(')


def exercised_features(features_dir):
    features = {}
    for path in sorted(pathlib.Path(features_dir).glob('*.dart')):
        body = re.search(r'^void exercise\w+\(\) \{\n(.*?)^\}', path.read_text(), re.M | re.S)
        if body:
            features[path.stem] = re.findall(r'^\s*(?:use\()?(\w+)(?:<[^>]*>)?\(', body[1], re.M)
    return features


def written_functions(dart_dir):
    functions = {}
    for path in pathlib.Path(dart_dir).rglob('*.dart'):
        lines = path.read_text(errors='replace').split('\n')
        for index, line in enumerate(lines):
            start = FUNCTION_START.match(line)
            if not start or index + 1 >= len(lines):
                continue
            body = []
            for following_index in range(index + 2, len(lines)):
                following = lines[following_index]
                other = FUNCTION_START.match(following)
                if other and len(other[1]) <= len(start[1]):
                    break
                body.append(following)
                if following.startswith(start[1] + '}'):
                    break
            is_dart = not lines[index + 1].lstrip().startswith('//') and f"UnimplementedError('decompiled: {start[2]}')" not in '\n'.join(body)
            functions[start[2]] = (lines[index + 1].strip(), body, is_dart, path.relative_to(dart_dir).as_posix())
    return functions


def functions_by_name(functions):
    addresses = collections.defaultdict(list)
    for address, (header, _, _, path) in functions.items():
        if declared := DECLARED_NAME.search(header):
            addresses[declared[1]].append((path, address))
    return addresses


def called_function(declarations, name, calling_path):
    path, address = min(declarations, key=lambda declaration: declaration[0] != calling_path)
    library = 'recovered' if path == 'recovered.dart' else f'package:{path}'
    return address, f'[{library}] ::{"__unknown_function__" if name.startswith("fn_0x") else name}'


def calls_of_exercise_function(functions, addresses, stem):
    name = 'exercise' + ''.join(part.capitalize() for part in stem.split('_'))
    for header, body, is_dart, path in functions.values():
        if not re.match(rf'^void {name}\(\)', header):
            continue
        calls = []
        for line in body:
            dart = line if is_dart else line.replace('//', '', 1)
            if not is_dart and (match := CALL.match(line)):
                address, name = match['address'] or match['asm_address'], match['name'] or match['asm_name']
                if not re.match(r'\w+Stub\b', name):
                    calls.append((address, name))
            elif merged := MERGED_FEATURE_RESULT.match(dart):
                name = merged[1] or merged[2]
                calls.append((name, name))
            elif (match := DART_CALL.match(dart)) and match[1] in addresses:
                calls.append(called_function(addresses[match[1]], match[1], path))
        return calls
    return []


def statuses(dart_dir, features_dir):
    functions = written_functions(dart_dir)
    features = exercised_features(features_dir)
    addresses = functions_by_name(functions)
    calls = {stem: calls_of_exercise_function(functions, addresses, stem) for stem in features}
    # Every feature call is made between calls of unknown() and use(), which are the two functions called most.
    helpers = {address for address, _ in collections.Counter(address for stem_calls in calls.values() for address, _ in stem_calls).most_common(2)}
    result = {}
    for stem, names in features.items():
        targets = [(address, description) for address, description in calls[stem] if address not in helpers]
        if len(targets) != len(names):
            for name in names:
                address = dict(addresses[name]).get(f'testapp/features/{stem}.dart')
                if address is None:
                    result[f'{stem}.{name}'] = 'unaligned'
                else:
                    result[f'{stem}.{name}'] = 'dart' if functions[address][2] else 'assembly'
            continue
        for name, (address, description) in zip(names, targets):
            called_name = re.search(r'(\w+)$', description)[1]
            is_feature_library = f'[package:testapp/features/{stem}.dart]' in description or '[recovered]' in description
            if called_name not in (name, '__unknown_function__') or not is_feature_library:
                result[f'{stem}.{name}'] = f'merged with {called_name}'
            elif address not in functions:
                result[f'{stem}.{name}'] = 'not written'
            else:
                result[f'{stem}.{name}'] = 'dart' if functions[address][2] else 'assembly'
    return result


arguments = sys.argv[1:]
options = dict(zip(arguments[2::2], arguments[3::2]))
after = statuses(arguments[1], arguments[0])
if '--compare' in options:
    before = statuses(options['--compare'], arguments[0])
    for name, status in after.items():
        if before.get(name) != status:
            print(f'  {name}: {before.get(name)} -> {status}')
    sys.exit()
by_file = collections.defaultdict(list)
for name, status in after.items():
    stem, feature = name.split('.', 1)
    by_file[stem].append((feature, status))
for stem, features in by_file.items():
    print(f'{stem}: {sum(status == "dart" for _, status in features)} of {len(features)} as Dart')
    others = collections.defaultdict(list)
    for feature, status in features:
        if status.startswith('merged'):
            others['merged'].append(f'{feature} ({status.removeprefix("merged with ")})')
        elif status != 'dart':
            others[status].append(feature)
    for status, names in others.items():
        print(f'  {status}: {", ".join(names)}')
counts = collections.Counter('merged' if status.startswith('merged') else status for status in after.values())
print('total: ' + ', '.join(f'{count} {status}' for status, count in counts.most_common()) + f' of {len(after)}')
