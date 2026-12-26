import collections
import pathlib
import re
import subprocess

STATEMENT_END = re.compile(r';(?: //.*)?$')
BODY_START = re.compile(r'\{(?: //.*)?$')
FUNCTION_START = re.compile(r'^(\s*)// 0x[0-9a-f]+ bytes at 0x[0-9a-f]+$')
UNKNOWN_ARGUMENTS = re.compile(r'/\* unknown (?:type )?arguments \*/')
IGNORED_ARGUMENTS = re.compile(r'/\* ignores its arguments and returns \w+ \*/\([^()]*\)')
IMPORT_OUTSIDE_FEATURES = re.compile(r"^import '(?!dart:|\w+\.dart|\.\./recovered\.dart).*\n", re.M)


def functions(lines):
    for index, line in enumerate(lines[:-1]):
        start = FUNCTION_START.match(line)
        if start and not lines[index + 1].lstrip().startswith('//'):
            header = index + 1
            end = start[1] + '}' if BODY_START.search(lines[header]) else ''
            last = next((i for i in range(header, len(lines)) if (lines[i].startswith(end) and i > header if end else STATEMENT_END.search(lines[i]))), header)
            yield header, last


def lines_outside_functions(dart, line_indexes):
    lines = dart.split('\n')
    all_functions = list(functions(lines))
    return [lines[index] for index in line_indexes if not any(header <= index <= last for header, last in all_functions)]


def make_incomplete(path, line_indexes):
    lines = path.read_text().split('\n')
    all_functions = list(functions(lines))
    for index in line_indexes:
        around = [(last - header, header, last) for header, last in all_functions if header <= index <= last]
        if not around:
            lines[index] = ''
            continue
        _, header, last = min(around)
        is_body_replaceable = index != header and BODY_START.search(lines[header])
        for i in range(header + 1 if is_body_replaceable else header, last if is_body_replaceable else last + 1):
            lines[i] = ''
        if is_body_replaceable:
            lines[header + 1] = 'incomplete();'
    path.write_text('\n'.join(lines))


def errors(package):
    output = subprocess.run(['dart', 'analyze', '--format=machine', '.'], cwd=package, capture_output=True, text=True).stdout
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
