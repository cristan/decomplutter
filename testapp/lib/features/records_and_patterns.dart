import 'support.dart';

@neverInline
(int, int) positionalRecord(List<int> numbers) => (numbers.first, numbers.last);

@neverInline
({String name, int age}) namedRecord(String name, int age) => (name: name, age: age);

@neverInline
(int, int) recordOfCall(List<int> numbers) => positionalRecord(numbers);

@neverInline
(int, int) swappedRecord(List<int> numbers) {
  final (first, last) = positionalRecord(numbers);
  return (last, first);
}

@neverInline
int recordField((int, int) pair) => pair.$1 + pair.$2;

@neverInline
String namedRecordField(({String name, int age}) person) => '${person.name} is ${person.age}';

@neverInline
List<String> recordFieldsInClosure(List<(String, int)> addresses) => addresses.map((address) => '${address.$1}:${address.$2}').toList();

@neverInline
List<String> namedRecordFieldsInClosure(List<({String ip, int port})> addresses) => addresses.map((address) => '${address.ip}:${address.port}').toList();

@neverInline
List<double> doubleRecordFieldsInClosure(List<(double, double)> sizes) => sizes.map((size) => size.$1 * size.$2).toList();

@neverInline
(String, int, bool) recordOfThree(String a, int b, bool c) => (a, b, c);

@neverInline
(String, int, String?, {bool https}) recordWithNullAndNamedField(String ip, int port, bool https) => (ip, port, null, https: https);

@neverInline
String recordFieldsOnTwoPaths(bool isRightToLeft, int? start, int? end) {
  final (:left, :right) = isRightToLeft ? (right: start, left: end) : (left: start, right: end);
  return 'left: $left, right: $right';
}

@neverInline
Record mayFlingLTRB(bool isAllowed) => isAllowed ? const (true, true, true, true) : const (false, false, false, false);

@neverInline
List<({String group, int port})> multicastAddresses(List<({String group, int port})>? addresses) =>
    addresses ?? const [(group: '224.0.0.167', port: 53317)];

@neverInline
int destructuring(List<int> numbers) {
  final (first, last) = positionalRecord(numbers);
  return first + last;
}

@neverInline
String destructuringNamed(String fullName, int years) {
  final (:name, :age) = namedRecord(fullName, years);
  return '$name $age';
}

@neverInline
String ifCaseMap(Map<String, Object?> json) {
  if (json case {'name': String name, 'age': int age}) {
    return '$name is $age';
  }
  return 'invalid';
}

@neverInline
String ifCaseList(List<int> numbers) {
  if (numbers case [final first, final second, ...]) {
    return '$first then $second';
  }
  return 'too short';
}

@neverInline
String switchOnPatterns(Object value) => switch (value) {
  int number when number > 0 => 'positive int',
  int() => 'other int',
  String(length: 0) => 'empty string',
  String text => 'string $text',
  (int a, int b) => 'pair $a, $b',
  _ => 'other',
};

@neverInline
String switchOnRecord(bool a, bool b) => switch ((a, b)) {
  (true, true) => 'both',
  (true, false) || (false, true) => 'one',
  (false, false) => 'none',
};

@neverInline
String nullCheckPattern(String? name) => switch (name) {
  final value? => 'Hello, $value',
  null => 'Hello, stranger',
};

@entryPoint
void exerciseRecordsAndPatterns() {
  use(positionalRecord(unknown()));
  use(namedRecord(unknown(), unknown()));
  use(recordOfCall(unknown()));
  use(swappedRecord(unknown()));
  use(recordField(unknown()));
  use(namedRecordField(unknown()));
  use(recordFieldsInClosure(unknown()));
  use(namedRecordFieldsInClosure(unknown()));
  use(doubleRecordFieldsInClosure(unknown()));
  use(recordOfThree(unknown(), unknown(), unknown()));
  use(recordWithNullAndNamedField(unknown(), unknown(), unknown()));
  use(recordFieldsOnTwoPaths(unknown(), unknown(), unknown()));
  use(mayFlingLTRB(unknown()));
  use(multicastAddresses(unknown()));
  use(destructuring(unknown()));
  use(destructuringNamed(unknown(), unknown()));
  use(ifCaseMap(unknown()));
  use(ifCaseList(unknown()));
  use(switchOnPatterns(unknown()));
  use(switchOnRecord(unknown(), unknown()));
  use(nullCheckPattern(unknown()));
}
