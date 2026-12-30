import 'dart:typed_data';

import 'package:test/test.dart';
import 'package:testapp/features/classes.dart';
import 'package:testapp/features/collections.dart';

import 'never_constant.dart';

void main() {
  test('doubles read from a constant list', () {
    expect([constantListOfDoubles(0), constantListOfDoubles(2)], [0.03035269835488375, 0.15176349177441875]);
  });

  test('type of a field that the app dropped', () {
    final openPorts = OpenPorts()..add(53317);
    openPorts.add(443);
    expect(openPorts.summary, '53317, 443');
  });

  test('list element at an offset above 255', () {
    expect(listElementAtLargeOffset(longListLiteral()), 511);
  });

  test('writes elements without an index check as elements, not fields', () {
    final ports = listFilledIndexAssignment(-1);
    expect(listIndexAfterHigherIndex(ports, 8080), 443);
    expect(ports, [443, 53317, 8080]);
  });

  test('reads of typed data with an unknown class', () {
    expect(typedListRead(typedListIndexAssignment(137)), 208);
  });

  test('write to typed data with the check that it is not unmodifiable', () {
    final bytes = typedListIndexAssignment(137);
    typedListParameterIndexAssignment(bytes, 3, 13);
    expect(bytes, [137, 80, 78, 13]);
    expect(() => typedListParameterIndexAssignment(bytes.asUnmodifiableView(), 3, 71), throwsA(isA<UnsupportedError>()));
    expect(bytes, [137, 80, 78, 13]);
  });

  test('read and write of typed data with elements of 2 bytes', () {
    final samples = Int16List.fromList([2, -8]);
    expect(typedListParameterOrAssignment(samples, 1, 4), -4);
    expect(typedListParameterOrAssignment(samples, 0, 4096), 4098);
    expect(samples, [4098, -4]);
  });

  test('writes names[0] as an element in a loop that starts at 1', () {
    expect(firstElementReadInLoopFromOne(listFilledWithName('DCIM', 'DCIM')), 2);
    expect(firstElementReadInLoopFromOne(listFilledWithName('DCIM', 'Music')), 1);
  });

  test('writes Uint32List elements as elements, not fields', () {
    expect(uint32List(-1), [443, 0, 8080, 0, 443, 4294967295]);
  });

  test('list literal with more than 61 elements', () {
    expect(longListLiteral().sublist(61), [510, 511]);
  });

  test('keeps only the numbers above zero', () {
    expect(listWhere([-1, 0, 1]), [1]);
  });

  test('removes the zeros from a list', () {
    expect(listRemoveWhere([443, 0, 53317, 0]), [443, 53317]);
  });

  test('tells whether a list has a port', () {
    expect(listContains([443, 53317], 53317), true);
    expect(listContains([443, 53317], 8080), false);
  });

  test('adds the size to a list only for an admin', () {
    expect(collectionIfWithCall(true, 44620095), ['home', '44620.1 KB']);
    expect(collectionIfWithCall(false, 44620095), ['home']);
  });

  test('shows the settings page only to an admin', () {
    expect(collectionIf(true), ['home', 'settings', 'about']);
    expect(collectionIf(false), ['home', 'about']);
  });

  test('puts the chosen theme in the settings', () {
    expect(mapLiteral('dark'), {'theme': 'dark', 'language': 'en'});
  });

  test('preserves standard and identity hash map key behavior', () {
    final first = Point(1, 2);
    final equal = Point(1, 2);
    final standard = standardHashMap()..[first] = 1;
    expect(standard[equal], 1);
    final identity = identityHashMap()..[first] = 2;
    expect(identity.containsKey(equal), false);
  });

  test('preserves standard and identity hash set key behavior', () {
    final first = Point(1, 2);
    final equal = Point(1, 2);
    final standard = standardHashSet()..add(first);
    expect(standard.contains(equal), true);
    final identity = identityHashSet()..add(first);
    expect(identity.contains(equal), false);
  });

  test('list literal with null', () {
    expect((OpenPorts()..add(53317)).props, [[53317], null]);
  });

  test('list literal of nulls', () {
    expect(OpenPorts().unsetProps, [null, null]);
  });

  test('finds the first number above ten, or -1 when there is none', () {
    expect([listFirstWhere([1, 443, 53317]), listFirstWhere([1])], [443, -1]);
  });

  test('tells whether a list has a negative number', () {
    expect(listAny([0, 53317]), false);
    expect(listAny([443, -1]), true);
  });

  test('replaces the first number of a list', () {
    expect(listIndexAssignment([443, 53317], -1), [-1, 53317]);
  });

  test('names a season by its number', () {
    expect([constListIndex(1), constListIndex(3)], ['spring', 'autumn']);
  });

  test('replaces the second name in a copied list', () {
    expect(copiedListIndexAssignment(['Documents', 'DCIM', 'Music'], 1, 'Pictures'), ['Documents', 'Pictures', 'Music']);
  });

  test('replaces both folders when the second has no name', () {
    expect(constantIndexAssignments(['Pictures', '']), ['Documents', 'DCIM']);
    expect(constantIndexAssignments(['Pictures', 'Music']), ['Pictures', 'Music']);
  });

  test('adds the music folder to a copied list', () {
    expect(listAddConstant(['Documents', 'DCIM']), ['Documents', 'DCIM', 'Music']);
  });

  test('replaces two or more folders with another one', () {
    expect(listAddAfterClear(['Documents'], 'Music'), ['Documents']);
    expect(listAddAfterClear(['Documents', 'DCIM'], 'Music'), ['Music']);
  });

  test('names a permission by its number', () {
    expect([listLiteralIndex(0), listLiteralIndex(2)], ['denied', 'restricted']);
    expect(() => listLiteralIndex(3), throwsA(isA<RangeError>()));
  });

  test('replaces one of several opacities with half of another', () {
    expect(listAssignCalculatedDouble([0.1, 0.5], 1, 0.5), [0.1, 0.25]);
    expect(() => listAssignCalculatedDouble([0.1, 0.5], 2, 0.5), throwsA(isA<RangeError>()));
  });

  test('leaves out the last folder of a path, which an empty path does not have', () {
    expect(listRemoveLast(['Documents', 'DCIM']), ['Documents']);
    expect(() => listRemoveLast([]), throwsA(isA<RangeError>()));
  });

  test('adds two folders only when there is no other folder', () {
    expect(listAddWhenEmpty([]), ['Music', 'DCIM']);
    expect(listAddWhenEmpty(['Documents']), ['Documents']);
  });

  test('adds the music folder only when there is one other folder', () {
    expect(listAddSecond([]), []);
    expect(listAddSecond(['Documents']), ['Documents', 'Music']);
    expect(listAddSecond(['Documents', 'DCIM']), ['Documents', 'DCIM']);
  });

  test('puts a slash between two folders, but not before the first', () {
    expect(listAddTwoWhenNotEmpty([], 'Music'), ['Music']);
    expect(listAddTwoWhenNotEmpty(['Music'], 'DCIM'), ['Music', '/', 'DCIM']);
  });

  test('adds a port, then three times the length that the list had after that', () {
    expect(listAddEarlierLength(53317, 3), [53317, 1, 1, 1]);
  });

  test('lists only the tones that have enough contrast', () {
    expect(listAddDoubles(86.47110254503178, -1), [86.47110254503178]);
    expect(listAddDoubles(-1, 42.46464336877511), [42.46464336877511]);
  });

  test('lists the waiting times: one second and five minutes', () {
    expect(neverConstant(constListOfObjects)().toString(), '[0:00:01.000000, 0:05:00.000000]');
  });

  test('keeps a name once when it is added twice', () {
    expect(setLiteral('Documents'), {'Documents', 'b'});
    expect(setLiteral('b'), {'b'});
  });

  test('gives the sizes of folders without their names', () {
    expect(mapValues('DCIM', 599), [599]);
  });

  test('Map.values of a map literal', () {
    expect(mapLiteralValues('Music', 137), [599, 137]);
  });

  test('MapEntry', () {
    expect(mapMap({'DCIM': 599}), {599: 'DCIM'});
  });

  test('constant MapEntry', () {
    expect(listOfConstMapEntry().toString(), '[MapEntry(DCIM: 599)]');
  });

  test('switch on an int that is compared as an object', () {
    final (length, names) = listLengthBeforeLastAdd([], 1);
    expect(length, 1);
    expect(names, ['Music', 'DCIM']);
    final (secondLength, secondNames) = listLengthBeforeLastAdd(['Documents', 'Pictures'], 1);
    expect(secondLength, 2);
    expect(secondNames, ['Documents', 'Pictures']);
  });

  test('starts a list of numbers with zeros', () {
    expect(typedListOfZeros(3), [0.0, 0.0, 0.0]);
  });

  test('starts a list with two empty places', () {
    expect(listOfNulls(), [null, null]);
  });

  test('fills a list with a name, except for the last place', () {
    expect(listFilledWithName('dark', 'light'), ['dark', 'light']);
  });

  test('adds 16 to a number, and removes it again the second time', () {
    expect([typedListXorAssignment(2), typedListXorAssignment(2)], [16, 0]);
  });

  test('starts a PNG file with its signature', () {
    expect(typedListIndexAssignment(137), [137, 80, 78, 71]);
  });

  test('adds 4096 to a number, and removes it again the second time', () {
    expect([uint16ListXorAssignment(2), uint16ListXorAssignment(2)], [4096, 0]);
  });

  test('turns a number that is 1 too high for an Int32List into the lowest one', () {
    expect(storedInInt32List(2147483648, 0), -2147483648);
  });

  test('lowers a number in a list below zero', () {
    expect([int32ListDecrement(2), int32ListDecrement(2)], [-1, -2]);
  });

  test('swaps two names', () {
    expect(listFilledSwap('DCIM', 'Music'), ['Music', 'DCIM']);
  });

  test('lists the web ports, then the port of LocalSend', () {
    expect(listFilledIndexAssignment(53317), [443, 8080, 53317]);
  });

  test('gives the weights of two neighboring pixels', () {
    expect(typedListOfFloats(), [
      [-0.0625, 0.5625],
    ]);
  });

  test('gives the previous weight, slightly rounded by the list', () {
    typedListOfFloatsInTopLevelVariable(0.1);
    expect(typedListOfFloatsInTopLevelVariable(-0.0625), 0.10000000149011612);
  });

  test('tells how far the latitude moved since the last time', () {
    typedListInTopLevelVariable(52.25);
    expect(typedListInTopLevelVariable(51.75), -0.5);
  });

  test('tells whether exactly one folder is left after adding and removing', () {
    addFolder('DCIM');
    expect(haveOneElement(), [true, true]);
    addFolder('Music');
    expect(haveOneElement(), [false, false]);
    removeFolder('DCIM');
    expect(haveOneElement(), [true, false]);
    removeFolder('DCIM');
    expect(haveOneElement(), [true, true]);
  });

  test('containsKey and contains', () {
    expect([isCounted('Documents'), isFolder('Documents')], [false, false]);
    addFolder('Documents');
    expect([isCounted('Documents'), isFolder('Documents')], [true, true]);
    removeFolder('Documents');
    removeFolder('Documents');
  });

  test('gives a new footnote the next number and a known one its own', () {
    expect([footnoteNumber('note'), footnoteNumber('first'), footnoteNumber('note')], ['1', '2', '1']);
  });

  test('sorts names from short to long', () {
    expect(listSort(['Documents', 'DCIM', 'Pictures']), ['DCIM', 'Pictures', 'Documents']);
  });

  test('copies a list of texts, but not into a list of numbers', () {
    expect(listCopyWithTypeArgument<String>(['Music', 'Documents']), ['Music', 'Documents']);
    expect(listCopyWithTypeArgument<String>(['Music', 'Documents']) is List<int>, false);
  });

  test('makes lists of texts, but not lists of numbers', () {
    expect(listLiteralWithTypeArgument<String>('Music', 'Documents'), ['Music', 'Documents']);
    expect(listLiteralWithTypeArgument<String>('Music', 'Documents') is List<int>, false);
  });

  test('makes a set of texts, but not a set of numbers', () {
    expect(setLiteralWithTypeArgument<String>('Music'), {'Music'});
    expect(setLiteralWithTypeArgument<String>('Music') is Set<int>, false);
  });

  test('makes a map with numbers, but not one with texts', () {
    expect(mapLiteralWithTypeArgument<int>('port', 53317), {'port': 53317});
    expect(mapLiteralWithTypeArgument<int>('port', 53317) is Map<String, String>, false);
  });

  test('makes a list for texts with an empty place for each folder', () {
    final folders = neverConstant(['Music', 'Documents']);
    expect(listOfNullsWithTypeArgument<String>(folders.length), [null, null]);
    expect(listOfNullsWithTypeArgument<String>(folders.length) is List<int?>, false);
  });

  test('removes the count of a folder, and gives nothing for a folder without one', () {
    final counts = {'DCIM': 2, 'Download': 1};
    expect(mapRemove(counts, 'DCIM'), 2);
    expect(mapRemove(counts, 'DCIM'), null);
    expect(counts, {'Download': 1});
  });

  test('constant list', () {
    expect(neverConstant(constList)(), ['a', 'b', 'c']);
  });

  test('constant map', () {
    expect(neverConstant(constMap)(), {'one': 1, 'two': 2});
  });

  test('spread', () {
    expect(spread([443], [53317]), [443, 53317]);
  });

  test('null-aware spread', () {
    expect(nullAwareSpread([443]), [0, 443]);
    expect(nullAwareSpread(neverConstant(null)), [0]);
  });

  test('map literal inside a map literal', () {
    expect(nestedMap('dark', null), {'old': {'theme': 'dark'}, 'new': null});
  });

  test('public constant of a class with a private constructor', () {
    expect(constantOfClassWithPrivateConstructor(neverConstant(true)), Endian.little);
    expect(constantOfClassWithPrivateConstructor(neverConstant(false)), Endian.big);
  });

  test('map assignment in a loop', () {
    expect(mapAssignmentInLoop(['DCIM', 'Music', 'DCIM']), {'DCIM': 2, 'Music': 1});
  });

  test('map assignment of a constant in a loop', () {
    expect(mapAssignmentOfConstantInLoop(['localhost', '224.0.0.167']), {'localhost': 53317, '224.0.0.167': 53317});
  });

  test('Set.add with a result in a loop', () {
    expect(setAddInLoop(['DCIM', 'Music', 'DCIM']), ['DCIM']);
  });

  test('List.unmodifiable', () {
    final names = ['DCIM', 'Music'];
    final copy = listUnmodifiable(names);
    names.removeLast();
    expect(copy, ['DCIM', 'Music']);
    expect(() => copy.add('Music'), throwsA(isA<UnsupportedError>()));
  });

  test('List.unmodifiable of a set', () {
    final copy = listUnmodifiableOfSet({'DCIM', 'Music'});
    expect(copy, ['DCIM', 'Music']);
    expect(() => copy.add('Music'), throwsA(isA<UnsupportedError>()));
  });

  test('toList of a set', () {
    expect(addressesWithPrimary('192.168.1.2', ['192.168.1.3', '192.168.1.2']), ['192.168.1.2', '192.168.1.3']);
  });
}
