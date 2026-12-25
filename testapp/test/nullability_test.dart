import 'package:test/test.dart';
import 'package:testapp/features/nullability.dart';

import 'hidden_from_compiler.dart';

void main() {
  test('uses the fallback only when there is no value', () {
    expect(ifNullWithParameter(hiddenFromCompiler(null), hiddenFromCompiler('light')), 'light');
    expect(ifNullWithParameter(hiddenFromCompiler('dark'), hiddenFromCompiler('light')), 'dark');
  });

  test('tells whether two numbers that can be missing are the same', () {
    expect(nullableIntEquality(443, 443), true);
    expect(nullableIntEquality(443, 53317), false);
    expect(nullableIntEquality(null, null), true);
    expect(nullableIntEquality(null, 443), false);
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

  test('has no length for a missing name', () {
    expect(nullAwareAccess(hiddenFromCompiler(null)), null);
    expect(nullAwareAccess(hiddenFromCompiler('DCIM')), 4);
  });

  test('gives false for a setting that is turned off or has no value', () {
    expect(ifNullInConditionalExpression(hiddenFromCompiler(true), hiddenFromCompiler('dark')), 'dark');
    expect(ifNullInConditionalExpression(hiddenFromCompiler(true), hiddenFromCompiler(null)), false);
    expect(ifNullInConditionalExpression(hiddenFromCompiler(false), hiddenFromCompiler('dark')), false);
  });

  test('gives the name before the last one, or "none" without names', () {
    expect(sameCallAfterNullCheck(['Documents', 'DCIM']), 'Documents');
    expect(sameCallAfterNullCheck([]), 'none');
  });
}
