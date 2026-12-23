#!/usr/bin/env python3
# usage: run-features.py <testapp lib/features dir> <dart/ dir of the decompiled testapp.apk> [--all]
# Runs the test app's features that dart/ writes as Dart, and their source, with the same inputs.
# Prints the features that return, print or throw something else, change the inputs they are given differently, or don't finish.
# With --all, prints the result of every feature:
# "incomplete": it needs a function that is assembly, has unknown arguments or doesn't compile.
# "partly the same": it is incomplete with some inputs, and the same with the others.
# "same class": it returns an object without a toString, so only its class was compared.
# "only throws": its source throws with every input.
# "no input": this script has no value of a type that it takes.
# Doesn't compare static fields, objects made for a single call, or functions that take something else than one int.
# Skips the files that import Flutter, which plain Dart can't run.
import collections
import pathlib
import re
import signal
import subprocess
import sys
import tempfile
import threading

FUNCTION_START = re.compile(r'^(\s*)// 0x[0-9a-f]+ bytes at 0x[0-9a-f]+$')
UNKNOWN_ARGUMENTS = re.compile(r'/\* unknown (?:type )?arguments \*/')
SECONDS_PER_FEATURE = 20
IMPORT_OUTSIDE_FEATURES = re.compile(r"^import '(?!dart:|\w+\.dart).*\n", re.M)

RUNNER = r'''
import 'dart:async';
import 'dart:isolate';
import 'dart:math';
import 'dart:typed_data';

import 'decompiled_calls.dart' as decompiled;
import 'inputs.dart';
import 'source_calls.dart' as source;

List<Object?> commonValues() => [
  null, true, false, 0, 1, -1, 2, 7, 42, 255, 1000, -17, 0.0, 1.0, -1.5, 2.25, 100.5, -0.4,
  '', 'a', 'Hello', ' padded ', '42', '3.5', 'a,b,c', 'north', 'production', '2026-12-23', 'https://example.com/?q=1', '{"name": "a", "age": 3}',
  <int>[], <int>[1], <int>[3, 1, 2], <int>[5, 5, 0, -4, 12], <String>[], <String>['b', 'a'], <List<int>>[[1, 2], [3]], <dynamic>[1, 'a', 2.5],
  <String, int>{}, <String, int>{'a': 1, 'Hello': 2}, <String, String>{'a': 'x'}, <String, dynamic>{'name': 'a', 'age': 3}, <String>{'a', 'b'},
  DateTime.utc(2026, 12, 23, 10, 30), DateTime.utc(2024, 2, 29), const Duration(minutes: 90), Duration.zero,
  Uint8List.fromList([1, 2, 255]), ByteData(8), (3, 4), (name: 'a', age: 3), (int value) => value + 1,
];

String show(Object? value) => switch (value) {
  Enum() => '${value.runtimeType}.${value.name}',
  String() => '"$value"',
  num() => '${value.runtimeType} $value',
  Map() => '${value.runtimeType} {${value.entries.map((entry) => '${show(entry.key)}: ${show(entry.value)}').join(', ')}}',
  List() => '${value.runtimeType} [${value.map(show).join(', ')}]',
  Iterable() => '[${value.map(show).join(', ')}]',
  Function() => 'a function',
  _ => '$value',
};

Future<String> outcome(Object? Function() feature) async {
  final printed = <String>[];
  used.clear();
  String result;
  try {
    result = await runZoned(() async {
      var returned = await feature();
      while (returned is Object? Function(int) || returned is Object? Function()) {
        returned = await (returned is Object? Function(int) ? returned(7) : (returned as Object? Function())());
      }
      return show(returned);
    }, zoneSpecification: ZoneSpecification(print: (_, _, _, line) => printed.add(line)));
  } catch (error) {
    result = 'throws ${error.runtimeType}';
  }
  return [result, if (printed.isNotEmpty) 'printed ${show(printed)}', if (used.isNotEmpty) 'used ${show(used)}'].join(', ');
}

List<Object?> createdOrIncomplete(List<Object?> Function() create, int length) {
  try {
    return create();
  } on UnimplementedError {
    return List.filled(length, incompleteValue);
  }
}

Future<String> compare(String name) async {
  final random = Random(1);
  var comparedRuns = 0;
  var incompleteRuns = 0;
  var showsOnlyClass = false;
  var onlyThrows = true;
  for (var run = 0; run < 300; run++) {
    callInputs.chosen.clear();
    appInputs.chosen.clear();
    final arguments = [for (final create in source.argumentCreators) create()];
    values = [...commonValues(), for (final created in arguments) ...created];
    choose = random.nextInt;
    final expected = await outcome(source.features[name]!);
    final inputs = [for (final index in callInputs.chosen) values[index]];
    if (lacksInput) return 'no input';
    values = [
      ...commonValues(),
      for (final (index, create) in decompiled.argumentCreators.indexed) ...createdOrIncomplete(create, arguments[index].length),
    ];
    callInputs.replayed = 0;
    appInputs.replayed = 0;
    isIncomplete = false;
    final actual = await outcome(decompiled.features[name]!);
    if (isIncomplete) {
      incompleteRuns++;
      continue;
    }
    comparedRuns++;
    onlyThrows = onlyThrows && expected.startsWith('throws');
    showsOnlyClass = showsOnlyClass || expected.contains("Instance of '");
    final changedInputs = [for (final index in callInputs.chosen) values[index]];
    if (expected != actual) {
      values = [...commonValues(), for (final create in source.argumentCreators) ...create()];
      return 'different: with (${[for (final index in callInputs.chosen) show(values[index])].join(', ')}) the source gives $expected, dart/ gives $actual';
    }
    if (show(inputs) != show(changedInputs)) return 'different: the source leaves its inputs as ${show(inputs)}, dart/ as ${show(changedInputs)}';
    if (callInputs.chosen.isEmpty && appInputs.chosen.isEmpty) break;
  }
  return switch (comparedRuns) {
    0 => 'incomplete',
    _ when onlyThrows => 'only throws',
    _ when showsOnlyClass => 'same class',
    _ when incompleteRuns > 0 => 'partly the same',
    _ => 'same',
  };
}

void main(List<String> arguments) async {
  for (final name in source.features.keys.skip(int.parse(arguments.single))) {
    print('$name\trunning');
    print('$name\t${await Isolate.run(() => compare(name))}');
  }
}
'''

INPUTS = r'''
var values = <Object?>[];
final used = <Object?>[];
late int Function(int) choose;
var lacksInput = false;
var isIncomplete = false;
final callInputs = Inputs();
final appInputs = Inputs();
const incompleteValue = #incomplete;

class Inputs {
  final chosen = <int>[];
  var replayed = 0;

  T chooseValue<T>() {
    final indexes = [for (var index = 0; index < values.length; index++) if (values[index] is T) index];
    lacksInput = indexes.isEmpty;
    chosen.add(indexes[choose(indexes.length)]);
    return values[chosen.last] as T;
  }

  dynamic replayValue() {
    final value = values[chosen[replayed++]];
    return value == incompleteValue ? incomplete() : value;
  }
}

Never incomplete() {
  isIncomplete = true;
  throw UnimplementedError();
}
'''

SOURCE_PRAGMAS = '''
const entryPoint = pragma('vm:entry-point', 'call');
const neverInline = pragma('vm:never-inline');
'''


def functions(lines):
    for index, line in enumerate(lines[:-1]):
        start = FUNCTION_START.match(line)
        if start and not lines[index + 1].lstrip().startswith('//'):
            header = index + 1
            end = start[1] + '}' if lines[header].endswith('{') else ''
            last = next((i for i in range(header, len(lines)) if (lines[i].startswith(end) and i > header if end else lines[i].endswith(';'))), header)
            yield header, last


def make_incomplete(path, line_indexes):
    lines = path.read_text().split('\n')
    all_functions = list(functions(lines))
    for index in line_indexes:
        around = [(last - header, header, last) for header, last in all_functions if header <= index <= last]
        if not around:
            lines[index] = ''
            continue
        _, header, last = min(around)
        is_body_replaceable = index != header and lines[header].endswith('{')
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


def feature_calls(source):
    body = re.search(r'^void exercise\w+\(\) \{\n(.*?)^\}', source, re.M | re.S)
    setups = {}
    for statement in re.findall(r'^  (\S.*);$', body[1], re.M) if body else []:
        setup = re.match(r'final (\w+) =', statement)
        if setup:
            setups[setup[1]] = statement
            continue
        used = re.fullmatch(r'use\((.*)\)', statement)
        call = f'return {used[1]};' if used else f'{statement}; return null;'
        needed = ''.join(f'{text}; ' for name, text in setups.items() if re.search(rf'\b{name}\b', statement))
        name = re.match(r'(?:\w+\.)?\w+', used[1] if used else statement)[0]
        yield name, needed + call


def calls_file(side, sources, unknown):
    lines = ["import 'inputs.dart';"]
    lines += [f"import '{side}/{stem}.dart' hide unknown, use;" for stem in sources]
    lines += [unknown, 'final features = <String, Object? Function()>{']
    lines += [f"'{stem}.{name}': () {{ {call} }}," for stem, source in sources.items() for name, call in feature_calls(source)]
    creators = [name for source in sources.values() for name in re.findall(r'^List<Object> (create\w+Arguments)\(\)', source, re.M)]
    return '\n'.join(lines + ['};', f'final argumentCreators = <List<Object?> Function()>[{", ".join(creators)}];'])


def run(features_dir, dart_dir, package):
    sources = {path.stem: path.read_text() for path in sorted(features_dir.glob('*.dart'))}
    sources = {stem: source for stem, source in sources.items() if 'package:flutter' not in source}
    (package / 'pubspec.yaml').write_text('name: features\nenvironment:\n  sdk: ^3.14.0\n')
    (package / 'main.dart').write_text(RUNNER)
    (package / 'inputs.dart').write_text(INPUTS)
    (package / 'source').mkdir()
    (package / 'decompiled').mkdir()
    for stem, source in sources.items():
        (package / 'source' / f'{stem}.dart').write_text(source)
        path = package / 'decompiled' / f'{stem}.dart'
        dart = IMPORT_OUTSIDE_FEATURES.sub('', (dart_dir / 'testapp/features' / f'{stem}.dart').read_text())
        dart = re.sub(r"throw UnimplementedError\('decompiled: 0x[0-9a-f]+'\)", 'incomplete()', dart)
        path.write_text(f"import '../inputs.dart';\n{dart}")
        make_incomplete(path, [index for index, line in enumerate(path.read_text().split('\n')) if UNKNOWN_ARGUMENTS.search(line.split('//')[0])])
    support = "import '../inputs.dart';\nvoid use(Object? result) => used.add(result);\n"
    (package / 'source/support.dart').write_text(support + SOURCE_PRAGMAS + 'T unknown<T>() => appInputs.chooseValue<T>();')
    (package / 'decompiled/support.dart').write_text(support + 'T unknown<T>() => appInputs.replayValue();')
    (package / 'source_calls.dart').write_text(calls_file('source', sources, 'T unknown<T>() => callInputs.chooseValue<T>();'))
    decompiled_calls = package / 'decompiled_calls.dart'
    decompiled_calls.write_text(calls_file('decompiled', sources, 'dynamic unknown() => callInputs.replayValue();'))
    for _ in range(10):
        by_file = errors(package)
        if not by_file:
            break
        for path, line_indexes in by_file.items():
            if path.name == decompiled_calls.name:
                lines = path.read_text().split('\n')
                for index in line_indexes:
                    lines[index] = re.sub(r'\(\) \{.*', '() => incomplete(),', lines[index])
                path.write_text('\n'.join(lines))
            elif path.parent.name == 'decompiled':
                make_incomplete(path, line_indexes)
            else:
                sys.exit(f'{path} does not compile: lines {sorted(index + 1 for index in line_indexes)}')
    else:
        sys.exit(f'still does not compile without the functions with errors: {", ".join(path.name for path in by_file)}')
    results = {}
    while True:
        process = subprocess.Popen(['dart', 'main.dart', str(len(results))], cwd=package, stdout=subprocess.PIPE, text=True)
        watchdog = threading.Timer(SECONDS_PER_FEATURE, process.kill)
        watchdog.start()
        for line in process.stdout:
            watchdog.cancel()
            name, results[name] = line.rstrip('\n').split('\t', 1)
            watchdog = threading.Timer(SECONDS_PER_FEATURE, process.kill)
            watchdog.start()
        watchdog.cancel()
        if process.wait() == -signal.SIGKILL and results[name] == 'running':
            results[name] = f'different: it still runs after {SECONDS_PER_FEATURE} seconds'
        elif process.returncode:
            sys.exit('running the features failed')
        else:
            return results


with tempfile.TemporaryDirectory() as folder:
    results = run(pathlib.Path(sys.argv[1]), pathlib.Path(sys.argv[2]), pathlib.Path(folder).resolve())
for name, result in results.items():
    if result.startswith('different'):
        print(f'  {name}: {result.removeprefix("different: ")}')
counts = collections.Counter(result.split(':')[0] for result in results.values())
print('total: ' + ', '.join(f'{count} {result}' for result, count in counts.most_common()))
if '--all' in sys.argv:
    print('\n'.join(f'  {name}: {result}' for name, result in results.items()))
