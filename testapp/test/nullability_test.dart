import 'package:test/test.dart';
import 'package:testapp/features/nullability.dart';

import 'hidden_from_compiler.dart';

void main() {
  test('uses the fallback only when there is no value', () {
    expect(ifNullWithParameter(hiddenFromCompiler(null), hiddenFromCompiler('light')), 'light');
    expect(ifNullWithParameter(hiddenFromCompiler('dark'), hiddenFromCompiler('light')), 'dark');
  });

  test('gives a number only when one is present', () {
    expect([nullableReturn(hiddenFromCompiler(true)), nullableReturn(hiddenFromCompiler(false))], [1, null]);
  });

  test('starts a new list only when there is none', () {
    expect(nullAwareAssignment(null), [1]);
    expect(nullAwareAssignment([443]), [443, 1]);
  });

  test('leaves out a missing name', () {
    expect(nullAwareElements(null, 'DCIM'), ['DCIM']);
    expect(nullAwareElements('Documents', 'DCIM'), ['Documents', 'DCIM']);
  });
}
