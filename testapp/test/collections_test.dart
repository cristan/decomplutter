import 'package:test/test.dart';
import 'package:testapp/features/collections.dart';

void main() {
  test('keeps only the numbers above zero', () {
    expect(listWhere([-1, 0, 1]), [1]);
  });

  test('puts the chosen theme in the settings', () {
    expect(mapLiteral('dark'), {'theme': 'dark', 'language': 'en'});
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

  test('lists the waiting times: one second and five minutes', () {
    expect(constListOfObjects().toString(), '[0:00:01.000000, 0:05:00.000000]');
  });

  test('keeps a name once when it is added twice', () {
    expect(setLiteral('Documents'), {'Documents', 'b'});
    expect(setLiteral('b'), {'b'});
  });

  test('starts a list of numbers with zeros', () {
    expect(typedListOfZeros(3), [0.0, 0.0, 0.0]);
  });

  test('starts a list with two empty places', () {
    expect(listOfNulls(), [null, null]);
  });

  test('sorts names from short to long', () {
    expect(listSort(['Documents', 'DCIM', 'Pictures']), ['DCIM', 'Pictures', 'Documents']);
  });
}
