import 'package:test/test.dart';
import 'package:testapp/features/objects.dart';

void main() {
  test('tells whether a text is empty, also when it was used before', () {
    expect(callAfterCallInBranch('', true), true);
    expect(callAfterCallInBranch('', false), true);
    expect(callAfterCallInBranch('LocalSend', true), false);
    expect(callAfterCallInBranch('LocalSend', false), false);
  });

  test('writes a number as text', () {
    expect(objectToString(443), '443');
  });

  test('counts the letters of a text, puts it in capitals and takes the first of a list', () {
    expect(dynamicPropertyGet('LocalSend') == 9, true);
    expect(dynamicMethodCall('dark'), 'DARK');
    expect(dynamicIndex(['ar', 'en']), 'ar');
  });

  test('tells the name alias from another name', () {
    expect(symbolComparison(#alias), true);
    expect(symbolComparison(#port), false);
  });
}
