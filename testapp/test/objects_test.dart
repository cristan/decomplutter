import 'package:test/test.dart';
import 'package:testapp/features/objects.dart';

import 'never_constant.dart';

void main() {
  test('tells whether a text is empty, also when it was used before', () {
    expect(callAfterCallInBranch('', true), true);
    expect(callAfterCallInBranch('', false), true);
    expect(callAfterCallInBranch('LocalSend', true), false);
    expect(callAfterCallInBranch('LocalSend', false), false);
  });

  test('gives a server with https another number than one without', () {
    expect([boolHashCode(53317, true), boolHashCode(53317, false)], [54410, 54416]);
  });

  test('writes a number as text', () {
    expect(objectToString(443), '443');
  });

  test('counts the letters of a text, puts it in capitals and takes the first of a list', () {
    expect(dynamicPropertyGet('LocalSend'), 9);
    expect(dynamicMethodCall('dark'), 'DARK');
    expect(dynamicIndex(['ar', 'en']), 'ar');
  });

  test('tells a list of texts from a text and from a list of numbers', () {
    expect(runtimeTypeComparison(['LocalSend']), true);
    expect(runtimeTypeComparison('LocalSend'), false);
    expect(runtimeTypeComparison([443]), false);
  });

  test('tells the name alias from another name', () {
    expect(symbolComparison(#alias), true);
    expect(symbolComparison(#port), false);
  });

  test('tells the constant object from a new one', () {
    expect(isConstObject(const Object()), true);
    expect(isConstObject(Object()), false);
    expect(isConstObject(neverConstant(tokenOfUnchanged)()), true);
  });

  test('tells whether two objects are the same, and compares numbers by their type and value', () {
    final names = ['LocalSend'];
    expect(identicalCheck(names, names), true);
    expect(identicalCheck(names, ['LocalSend']), false);
    expect(identicalCheck(0.1, 0.1), true);
    expect(identicalCheck(1, 1.0), false);
  });

  test('field passed to a function of the Dart SDK', () {
    final hashCode = objectHashCode(SharedFiles(['logo-32.png']));
    expect(hashCode == objectHashCode(SharedFiles(['logo-32.png'])), true);
    expect(hashCode == objectHashCode(SharedFiles(['LocalSend'])), false);
  });
}
