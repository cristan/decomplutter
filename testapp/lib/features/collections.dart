import 'dart:collection';
import 'dart:typed_data';

import 'classes.dart';
import 'type_system.dart';
import 'support.dart';

@neverInline
List<String> listLiteral(String item) => [item, 'b', 'c'];

@neverInline
List<int> longListLiteral() => [
  // dart format off
  100, 101, 102, 103,
  200, 201, 202, 203, 204, 205, 206, 207, 208, 226,
  300, 301, 302, 303, 304, 305, 306, 307, 308,
  400, 401, 402, 403, 404, 405, 406, 407, 408, 409, 410, 411, 412, 413, 414, 415, 416, 417, 418,
  421, 422, 423, 424, 425, 426, 428, 429, 431, 451,
  500, 501, 502, 503, 504, 505, 506, 507, 508, 510, 511,
  // dart format on
];

@neverInline
List<int> emptyList() => [];

@neverInline
List<String> constList() => const ['a', 'b', 'c'];

@neverInline
List<List<int>> nestedList(int a, int b) => [
  [a, b],
  [b, a],
];

@neverInline
List<int> listGenerate(int count) => List.generate(count, (index) => index * index);

@neverInline
List<String> listFilled(int count) => List.filled(count, '');

@neverInline
int listIndex(List<int> numbers) => numbers[1];

@neverInline
List<int> listIndexAssignment(List<int> numbers, int value) {
  numbers[0] = value;
  return numbers;
}

@neverInline
String constListIndex(int index) => const ['winter', 'spring', 'summer', 'autumn'][index];

@neverInline
List<String> copiedListIndexAssignment(List<String> names, int index, String name) {
  final copy = [...names];
  copy[index] = name;
  return copy;
}

@neverInline
List<String> constantIndexAssignments(List<String> names) {
  final copy = [...names];
  if (copy[1].isEmpty) {
    copy[0] = 'Documents';
    copy[1] = 'DCIM';
  }
  return copy;
}

@neverInline
List<int> listAdd(List<int> numbers, int value) {
  numbers.add(value);
  return numbers;
}

@neverInline
List<String> listAddConstant(List<String> names) {
  final copy = [...names];
  copy.add('Music');
  return copy;
}

@neverInline
List<String> listAddAfterAddAll(List<String> names) {
  final folders = ['Download'];
  folders.addAll(names);
  folders.add('Music');
  return folders;
}

@neverInline
List<String> listAddAfterClear(List<String> names, String name) {
  final copy = [...names];
  if (copy.length > 1) {
    copy.clear();
    copy.add(name);
  }
  return copy;
}

@neverInline
String listLiteralIndex(int index) => ['denied', 'granted', 'restricted'][index];

@neverInline
List<double> listAssignCalculatedDouble(List<double> opacities, int index, double opacity) {
  final copy = [...opacities];
  copy[index] = opacity * 0.5;
  return copy;
}

@neverInline
List<String> listRemoveLast(List<String> folders) {
  final path = [...folders];
  path.removeLast();
  return path;
}

@neverInline
List<String> listAddWhenEmpty(List<String> names) {
  final copy = [...names];
  if (copy.isEmpty) {
    copy.add('Music');
    copy.add('DCIM');
  }
  return copy;
}

@neverInline
List<String> listAddSecond(List<String> names) {
  final copy = [...names];
  if (copy.length == 1) {
    copy.add('Music');
  }
  return copy;
}

@neverInline
List<String> listAddTwoWhenNotEmpty(List<String> folders, String folder) {
  final path = [...folders];
  if (path.isNotEmpty) {
    path.add('/');
  }
  path.add(folder);
  return path;
}

@neverInline
List<int> listAddEarlierLength(int port, int count) {
  final numbers = <int>[];
  numbers.add(port);
  final length = numbers.length;
  for (var index = 0; index < count; index++) {
    numbers.add(length);
  }
  return numbers;
}

@neverInline
List<double> listAddDoubles(double lightTone, double darkTone) {
  final tones = <double>[];
  if (lightTone != -1) {
    tones.add(lightTone);
  }
  if (darkTone != -1) {
    tones.add(darkTone);
  }
  return tones;
}

@neverInline
int listLength(List<int> numbers) => numbers.length;

@neverInline
(int, List<String>) listLengthBeforeLastAdd(List<String> names, int count) {
  final copy = [...names];
  var length = copy.length;
  if (length < count) {
    copy.add('Music');
    length++;
  }
  switch (length) {
    case 1:
      copy.add('DCIM');
  }
  return (length, copy);
}

@neverInline
int listFirst(List<int> numbers) => numbers.first;

@neverInline
bool listContains(List<int> numbers, int value) => numbers.contains(value);

@neverInline
List<int> listMap(List<int> numbers) => numbers.map((number) => number * 2).toList();

@neverInline
List<int> listWhere(List<int> numbers) => numbers.where((number) => number > 0).toList();

@neverInline
int listFold(List<int> numbers) => numbers.fold(0, (total, number) => total + number);

@neverInline
int listReduce(List<int> numbers) => numbers.reduce((a, b) => a > b ? a : b);

@neverInline
bool listAny(List<int> numbers) => numbers.any((number) => number < 0);

@neverInline
bool listEvery(List<int> numbers) => numbers.every((number) => number > 0);

@neverInline
int listFirstWhere(List<int> numbers) => numbers.firstWhere((number) => number > 10, orElse: () => -1);

@neverInline
List<String> listSort(List<String> names) {
  names.sort((a, b) => a.length.compareTo(b.length));
  return names;
}

@neverInline
List<int> listReversed(List<int> numbers) => numbers.reversed.toList();

@neverInline
List<int> listSublist(List<int> numbers) => numbers.sublist(1, 3);

@neverInline
List<int> listRemoveWhere(List<int> numbers) {
  numbers.removeWhere((number) => number == 0);
  return numbers;
}

@neverInline
List<int> spread(List<int> first, List<int> second) => [...first, ...second];

@neverInline
List<int> nullAwareSpread(List<int>? numbers) => [0, ...?numbers];

@neverInline
List<String> collectionIf(bool admin) => ['home', if (admin) 'settings', 'about'];

@neverInline
List<String> collectionIfWithCall(bool admin, int bytes) => ['home', if (admin) extensionGetterOnInt(bytes)];

@neverInline
List<String> collectionFor(List<int> numbers) => ['start', for (final number in numbers) 'item $number'];

@neverInline
Map<String, String> mapLiteral(String theme) => {'theme': theme, 'language': 'en'};

@neverInline
Map<String, Object?> nestedMap(String theme, Object? newMap) => {
  'old': {'theme': theme},
  'new': newMap,
};

@neverInline
Map<String, Object?> nestedMapWithCall({Object? newMap}) => {
  'old': {'theme': extensionGetter()},
  'new': newMap,
};

@neverInline
Map<String, int> emptyMap() => {};

@neverInline
HashMap<Point, int> standardHashMap() => HashMap<Point, int>();

@neverInline
HashMap<Point, int> identityHashMap() => HashMap<Point, int>.identity();

@neverInline
HashSet<Point> standardHashSet() => HashSet<Point>();

@neverInline
HashSet<Point> identityHashSet() => HashSet<Point>.identity();

@entryPoint
HashMap<String, int> customHashMap() => HashMap<String, int>(
  equals: (left, right) => left.toLowerCase() == right.toLowerCase(),
  hashCode: (value) => value.toLowerCase().hashCode,
  isValidKey: (value) => value is String,
);

@neverInline
List<Duration> constListOfObjects() => const [Duration(seconds: 1), Duration(minutes: 5)];

@neverInline
Map<String, int> constMap() => const {'one': 1, 'two': 2};

@neverInline
String? mapLookup(Map<String, String> values, String key) => values[key];

@neverInline
Map<String, int> mapAssignment(Map<String, int> counts, String key) {
  counts[key] = (counts[key] ?? 0) + 1;
  return counts;
}

@neverInline
bool mapContainsKey(Map<String, int> counts, String key) => counts.containsKey(key);

@neverInline
List<String> mapKeys(Map<String, int> counts) => counts.keys.toList();

@neverInline
Map<String, int> mapFromIterable(List<String> words) => {for (final word in words) word: word.length};

final countOfFolder = <String, int>{};
final folders = <String>{};

@neverInline
void addFolder(String folder) {
  countOfFolder[folder] = 1;
  folders.add(folder);
}

@neverInline
bool isCounted(String folder) => countOfFolder.containsKey(folder);

@neverInline
bool isFolder(String folder) => folders.contains(folder);

@neverInline
void removeFolder(String folder) {
  if (countOfFolder.remove(folder) == null) {
    folders.remove(folder);
  }
}

@neverInline
List<bool> haveOneElement() => [countOfFolder.length == 1, folders.length == 1];

final _footnoteLabels = <String>[];

@neverInline
String footnoteNumber(String label) {
  var position = _footnoteLabels.indexOf(label);
  if (position < 0) {
    position = _footnoteLabels.length;
    _footnoteLabels.add(label);
  }
  return '${position + 1}';
}

@neverInline
int mapPutIfAbsent(Map<String, int> counts, String key) => counts.putIfAbsent(key, () => key.length);

@neverInline
int? mapRemove(Map<String, int> counts, String key) => counts.remove(key);

@neverInline
Map<String, int> mapAssignmentInLoop(List<String> names) {
  final positions = <String, int>{};
  for (var index = 0; index < names.length; index++) {
    positions[names[index]] = index;
  }
  return positions;
}

@neverInline
Map<String, int> mapAssignmentOfConstantInLoop(List<String> hosts) {
  final portOfHost = <String, int>{};
  for (var index = 0; index < hosts.length; index++) {
    portOfHost[hosts[index]] = 53317;
  }
  return portOfHost;
}

@neverInline
int mapForEach(Map<String, int> counts) {
  var total = 0;
  counts.forEach((key, value) => total += value);
  return total;
}

@neverInline
List<int> listExpand(List<List<int>> rows) => rows.expand((row) => row).toList();

@neverInline
List<int> listTakeSkip(List<int> numbers) => numbers.skip(1).take(2).toList();

@neverInline
Map<int, String> mapMap(Map<String, int> counts) => counts.map((key, value) => MapEntry(value, key));

@neverInline
List<MapEntry<String, int>> listOfConstMapEntry() => [const MapEntry('DCIM', 599)];

final _sizes = <String, int>{};

@neverInline
Iterable<int> mapValues(String name, int size) {
  _sizes[name] = size;
  return _sizes.values;
}

@neverInline
List<String> mapEntries(Map<String, int> counts) => counts.entries.map((entry) => entry.key).toList();

@neverInline
Iterable<int> mapLiteralValues(String folder, int size) {
  final sizes = <String, int>{'DCIM': 599};
  sizes[folder] = size;
  return sizes.values;
}

@neverInline
Set<String> setLiteral(String item) => {item, 'b'};

@neverInline
List<T> listLiteralWithTypeArgument<T>(T first, T second) => [first, second];

@neverInline
Set<T> setLiteralWithTypeArgument<T>(T item) => {item};

@neverInline
Map<String, T> mapLiteralWithTypeArgument<T>(String key, T value) => {key: value};

@neverInline
List<T> listCopyWithTypeArgument<T>(Iterable<T> items) => List.of(items);

@neverInline
List<String> addressesWithPrimary(String primary, List<String> addresses) => <String>{primary, ...addresses}.toList();

@neverInline
List<String> setAddInLoop(List<String> names) {
  final uniqueNames = <String>{};
  final repeatedNames = <String>[];
  for (var index = 0; index < names.length; index++) {
    if (!uniqueNames.add(names[index])) {
      repeatedNames.add(names[index]);
    }
  }
  return repeatedNames;
}

@neverInline
List<String> listUnmodifiable(Iterable<String> names) => List.unmodifiable(names);

// The compiler inlines the constructor in `listUnmodifiable`, but not here.
@neverInline
List<String> listUnmodifiableOfSet(Set<String> names) => List.unmodifiable(names);

@neverInline
bool setContains(Set<String> names, String name) => names.contains(name);

@neverInline
Set<int> listToSet(List<int> numbers) => numbers.toSet();

@neverInline
Uint8List typedList(int length) {
  final bytes = Uint8List(length);
  bytes[0] = 255;
  return bytes;
}

@neverInline
Float64List typedListOfZeros(int length) => Float64List(length);

@neverInline
List<String?> listOfNulls() => List.filled(2, null);

@neverInline
List<T?> listOfNullsWithTypeArgument<T>(int length) => List.filled(length, null);

@neverInline
List<String?> listFilledWithName(String name, String lastName) => List.filled(2, name)..[1] = lastName;

final _flags = Uint8List(4);

@neverInline
int typedListXorAssignment(int index) => _flags[index] ^= 16;

final _twoByteFlags = Uint16List(4);

@neverInline
int uint16ListXorAssignment(int index) => _twoByteFlags[index] ^= 4096;

final _numbers = Int32List(1);

@neverInline
int storedInInt32List(int number, int index) {
  _numbers[index] = number;
  return _numbers[index];
}

final _symbolCounts = Int32List(4);

@neverInline
int int32ListDecrement(int index) => --_symbolCounts[index];

@neverInline
Uint8List typedListIndexAssignment(int first) {
  final bytes = Uint8List(4);
  bytes[0] = first;
  bytes[1] = 80;
  bytes[2] = 78;
  bytes[3] = 71;
  return bytes;
}

@neverInline
void setBoth(List<String?> names, String first, String second) {
  names[0] = first;
  names[1] = second;
}

@neverInline
List<String?> listFilledSwap(String first, String second) {
  final names = List<String?>.filled(2, null);
  setBoth(names, first, second);
  final oldFirst = names[0];
  names[0] = names[1];
  names[1] = oldFirst;
  return names;
}

@neverInline
List<int?> listFilledIndexAssignment(int port) {
  final ports = List<int?>.filled(3, null);
  ports[0] = 443;
  ports[1] = 8080;
  ports[2] = port;
  return ports;
}

@neverInline
List<Float32List> typedListOfFloats() {
  final weights = Float32List(2);
  weights[0] = -0.0625;
  weights[1] = 0.5625;
  return [weights];
}

final _coordinates = Float64List(2);

@neverInline
double typedListInTopLevelVariable(double latitude) {
  final change = latitude - _coordinates[0];
  _coordinates[0] = latitude;
  return change;
}

final _weights = Float32List(1);

@neverInline
double typedListOfFloatsInTopLevelVariable(double weight) {
  final last = _weights[0];
  _weights[0] = weight;
  return last;
}

@neverInline
int typedListRead(Uint8List bytes) => bytes[0] + bytes[bytes.length - 1];

@neverInline
void typedListParameterIndexAssignment(Uint8List bytes, int index, int byte) => bytes[index] = byte;

@neverInline
int typedListParameterOrAssignment(Int16List samples, int index, int bits) => samples[index] |= bits;

@neverInline
double constantListOfDoubles(int index) => const [0.015176349177441876, 0.045529047532325624, 0.07588174588720938][index] * 2;

@neverInline
int listElementAtLargeOffset(List<int> codes) => codes[62];

@neverInline
int? listIndexAfterHigherIndex(List<int?> ports, int port) {
  ports[2] = port;
  ports[1] = 53317;
  return ports[0];
}

@neverInline
int firstElementReadInLoopFromOne(List<String?> names) {
  var count = 1;
  for (var index = 1; index < names.length; index++) {
    if (names[index] == names[0]) count++;
  }
  return count;
}

@neverInline
void uint32ListIndexAssignment(Uint32List numbers, int number) {
  numbers[5] = number;
  numbers[2] = 8080;
  numbers[0] = numbers[4];
}

@neverInline
Uint32List uint32List(int number) {
  final numbers = Uint32List(6);
  numbers[4] = 443;
  uint32ListIndexAssignment(numbers, number);
  return numbers;
}

@neverInline
int elementOfUint32ListParameterAtLargeOffset(Uint32List numbers) => numbers[70];

@pragma('vm:unsafe:no-bounds-checks')
@neverInline
int elementOfUint32ListWithoutIndexCheck(Uint32List numbers) => numbers.length > 70 ? numbers[70] : 0;

@neverInline
int typedListElementsAtLargeOffset(int number) {
  final numbers = Uint32List(100);
  numbers[70] = number;
  numbers[71] = 8080;
  return numbers[71] + elementOfUint32ListParameterAtLargeOffset(numbers) + elementOfUint32ListWithoutIndexCheck(numbers);
}

class Packet {
  final bytes = Uint8List(16);

  @neverInline
  int typedListReadWithTwoSizes() => bytes[7] + bytes.buffer.asByteData().getUint16(6, Endian.little);

  @neverInline
  int twoBytesReadAtIndex(int index) => bytes.buffer.asByteData().getUint16(index, Endian.little);

  @neverInline
  int fourBytesReadAtTwoOffsets() {
    final data = bytes.buffer.asByteData();
    return data.getUint32(0, Endian.little) ^ data.getUint32(12, Endian.little);
  }

  @neverInline
  void fourBytesWritten(int number) => bytes.buffer.asByteData().setUint32(4, number, Endian.little);
}

@neverInline
Uint8List fixedSizeCopyInLoop(int count) {
  final block = Uint8List(1024);
  final copy = Uint8List(1024);
  for (var index = 0; index < count; index++) {
    block[index] = 255;
    copy.setRange(0, 1024, block);
  }
  return copy;
}

@neverInline
int byteDataRead(ByteData data) => data.getUint32(0, Endian.little);

@neverInline
ByteData byteDataWrite() => ByteData(400)..setUint32(5, 8080, Endian.little);

@neverInline
Endian constantOfClassWithPrivateConstructor(bool isLittleEndian) => isLittleEndian ? Endian.little : Endian.big;

class OpenPorts {
  final _ports = <int>[];

  @neverInline
  void add(int port) => _ports.add(port);

  @neverInline
  String get summary => _ports.join(', ');

  @neverInline
  List<Object?> get props => [_ports, null];

  @neverInline
  List<Object?> get unsetProps {
    use(_ports.length);
    return [null, null];
  }
}

@entryPoint
void exerciseCollections() {
  use(addressesWithPrimary(unknown(), unknown()));
  final openPorts = OpenPorts()..add(unknown());
  use(openPorts.summary);
  use(openPorts.props);
  use(openPorts.unsetProps);
  use(listLiteral(unknown()));
  use(longListLiteral());
  use(emptyList());
  use(constList());
  use(nestedList(unknown(), unknown()));
  use(listGenerate(unknown()));
  use(listFilled(unknown()));
  use(listIndex(unknown()));
  use(listIndexAssignment(unknown(), unknown()));
  use(constListIndex(unknown()));
  use(copiedListIndexAssignment(unknown(), unknown(), unknown()));
  use(constantIndexAssignments(unknown()));
  use(listAdd(unknown(), unknown()));
  use(listAddConstant(unknown()));
  use(listAddAfterAddAll(unknown()));
  use(listAddAfterClear(unknown(), unknown()));
  use(listLiteralIndex(unknown()));
  use(listAssignCalculatedDouble(unknown(), unknown(), unknown()));
  use(listRemoveLast(unknown()));
  use(listAddWhenEmpty(unknown()));
  use(listAddSecond(unknown()));
  use(listAddTwoWhenNotEmpty(unknown(), unknown()));
  use(listAddEarlierLength(unknown(), unknown()));
  use(listAddDoubles(unknown(), unknown()));
  use(listLength(unknown()));
  use(listLengthBeforeLastAdd(unknown(), unknown()));
  use(listFirst(unknown()));
  use(listContains(unknown(), unknown()));
  use(listMap(unknown()));
  use(listWhere(unknown()));
  use(listFold(unknown()));
  use(listReduce(unknown()));
  use(listAny(unknown()));
  use(listEvery(unknown()));
  use(listFirstWhere(unknown()));
  use(listSort(unknown()));
  use(listReversed(unknown()));
  use(listSublist(unknown()));
  use(listRemoveWhere(unknown()));
  use(spread(unknown(), unknown()));
  use(nullAwareSpread(unknown()));
  use(collectionIf(unknown()));
  use(collectionIfWithCall(unknown(), unknown()));
  use(collectionFor(unknown()));
  use(mapLiteral(unknown()));
  use(nestedMap(unknown(), unknown()));
  use(nestedMapWithCall(newMap: unknown()));
  use(emptyMap());
  use(standardHashMap());
  use(identityHashMap());
  use(standardHashSet());
  use(identityHashSet());
  use(constListOfObjects());
  use(constMap());
  use(mapLookup(unknown(), unknown()));
  use(mapAssignment(unknown(), unknown()));
  use(mapContainsKey(unknown(), unknown()));
  use(mapKeys(unknown()));
  use(mapFromIterable(unknown()));
  addFolder(unknown());
  use(isCounted(unknown()));
  use(isFolder(unknown()));
  removeFolder(unknown());
  use(haveOneElement());
  use(footnoteNumber(unknown()));
  use(mapPutIfAbsent(unknown(), unknown()));
  use(mapRemove(unknown(), unknown()));
  use(mapRemove);
  use(mapForEach(unknown()));
  use(listExpand(unknown()));
  use(listTakeSkip(unknown()));
  use(mapMap(unknown()));
  use(listOfConstMapEntry());
  use(mapValues(unknown(), unknown()));
  use(mapEntries(unknown()));
  use(mapLiteralValues(unknown(), unknown()));
  use(setLiteral(unknown()));
  use(listLiteralWithTypeArgument<String>(unknown(), unknown()));
  use(setLiteralWithTypeArgument<String>(unknown()));
  use(mapLiteralWithTypeArgument<int>(unknown(), unknown()));
  use(listCopyWithTypeArgument<String>(unknown()));
  use(setContains(unknown(), unknown()));
  use(listToSet(unknown()));
  use(typedList(unknown()));
  use(typedListOfZeros(unknown()));
  use(listOfNulls());
  use(listOfNullsWithTypeArgument<String>(unknown()));
  use(listFilledWithName(unknown(), unknown()));
  use(typedListXorAssignment(unknown()));
  use(typedListIndexAssignment(unknown()));
  use(listFilledSwap(unknown(), unknown()));
  use(listFilledIndexAssignment(unknown()));
  use(typedListOfFloats());
  use(typedListInTopLevelVariable(unknown()));
  use(typedListOfFloatsInTopLevelVariable(unknown()));
  use(typedListRead(unknown()));
  typedListParameterIndexAssignment(unknown(), unknown(), unknown());
  use(typedListParameterOrAssignment(unknown(), unknown(), unknown()));
  use(uint16ListXorAssignment(unknown()));
  use(storedInInt32List(unknown(), unknown()));
  use(int32ListDecrement(unknown()));
  use(byteDataRead(unknown()));
  use(byteDataWrite());
  use(constantOfClassWithPrivateConstructor(unknown()));
  final packet = Packet();
  use(packet.typedListReadWithTwoSizes());
  use(packet.twoBytesReadAtIndex(unknown()));
  packet.fourBytesWritten(unknown());
  use(packet.fourBytesReadAtTwoOffsets());
  use(constantListOfDoubles(unknown()));
  use(listElementAtLargeOffset(longListLiteral()));
  use(typedListElementsAtLargeOffset(unknown()));
  use(listIndexAfterHigherIndex(listFilledIndexAssignment(unknown()), unknown()));
  use(firstElementReadInLoopFromOne(listFilledWithName(unknown(), unknown())));
  use(uint32List(unknown()));
  use(fixedSizeCopyInLoop(unknown()));
  use(mapAssignmentInLoop(unknown()));
  use(mapAssignmentOfConstantInLoop(unknown()));
  use(setAddInLoop(unknown()));
  use(listUnmodifiable(unknown()));
  use(listUnmodifiableOfSet(unknown()));
}
