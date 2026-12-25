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

  test('tells the name alias from another name', () {
    expect(symbolComparison(#alias), true);
    expect(symbolComparison(#port), false);
  });
}
