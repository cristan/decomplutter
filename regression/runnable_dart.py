import collections
import pathlib
import re
import shutil
import subprocess

STATEMENT_END = re.compile(r';(?: //.*)?$')
BODY_START = re.compile(r'\{(?: //.*)?$')
FUNCTION_START = re.compile(r'^(\s*)// 0x[0-9a-f]+ bytes at 0x[0-9a-f]+$')
UNKNOWN_ARGUMENTS = re.compile(r'/\* unknown (?:type )?arguments \*/')
IGNORED_ARGUMENTS = re.compile(r'/\* ignores its arguments and returns \w+ \*/ \([^()]*\)')
IMPORT_OUTSIDE_FEATURES = re.compile(r"^import '(?!dart:(?!ui')|\w+\.dart|\.\./recovered\.dart).*\n", re.M)


def functions(lines):
    for index, line in enumerate(lines[:-1]):
        if not FUNCTION_START.match(line):
            continue
        is_closure = BODY_START.search(lines[index - 1])
        if not is_closure and lines[index + 1].lstrip().startswith('//'):
            continue
        start = index - 1 if is_closure else index + 1
        has_initializers_below = lines[start + 1].lstrip().startswith(': ')
        header = next(i for i in range(start + 1, len(lines)) if BODY_START.search(lines[i]) or STATEMENT_END.search(lines[i])) if has_initializers_below else start
        has_body = BODY_START.search(lines[header])
        end = re.match(r'\s*', lines[start])[0] + '}' if has_body else ''
        last = next((i for i in range(header, len(lines)) if (lines[i].startswith(end) and i > header if end else STATEMENT_END.search(lines[i]))), header)
        body = range(index + 1 if is_closure else header + 1, last if has_body else header + 1)
        function = body if is_closure else range(start, last + 1)
        yield function, body


def lines_outside_functions(dart, line_indexes):
    lines = dart.split('\n')
    all_functions = list(functions(lines))
    return [lines[index] for index in line_indexes if not any(index in function for function, _ in all_functions)]


def make_incomplete(path, line_indexes):
    lines = path.read_text().split('\n')
    all_functions = list(functions(lines))
    for index in sorted(line_indexes, reverse=True):
        around = [(function, body) for function, body in all_functions if index in function]
        if not around:
            lines[index] = ''
            continue
        function, body = min(around, key=lambda ranges: len(ranges[0]))
        for i in body if index in body else function:
            lines[i] = ''
        if index in body:
            lines[body[0]] = 'incomplete();'
    path.write_text('\n'.join(lines))


def errors(package):
    output = subprocess.run([shutil.which('dart'), 'analyze', '--format=machine', '.'], cwd=package, capture_output=True, text=True).stdout
    by_file = collections.defaultdict(set)
    for line in output.splitlines():
        severity, _, _, path, line_number, *_ = line.split('|')
        if severity == 'ERROR':
            by_file[pathlib.Path(path)].add(int(line_number) - 1)
    return by_file


def line_indexes_of_unknown_arguments(dart):
    return [index for index, line in enumerate(dart.split('\n')) if UNKNOWN_ARGUMENTS.search(IGNORED_ARGUMENTS.sub('', line.split('//')[0]))]


def write_runnable_copy(decompiled_file, folder, library_defining_incomplete):
    dart = decompiled_file.read_text().replace("import '../../recovered.dart'", "import '../recovered.dart'")
    dart = IMPORT_OUTSIDE_FEATURES.sub('', dart)
    dart = re.sub(r"throw UnimplementedError\('decompiled: 0x[0-9a-f]+'\)", 'incomplete()', dart)
    path = folder / decompiled_file.name
    path.write_text(f"import '{library_defining_incomplete}';\n{dart}")
    make_incomplete(path, line_indexes_of_unknown_arguments(path.read_text()))
