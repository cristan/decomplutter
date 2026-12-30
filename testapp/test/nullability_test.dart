import 'package:test/test.dart';
import 'package:testapp/features/classes.dart';
import 'package:testapp/features/fields.dart';
import 'package:testapp/features/nullability.dart';

import 'never_constant.dart';

void main() {
  test('uses the fallback only when there is no value', () {
    expect(ifNullWithParameter(neverConstant(null), neverConstant('light')), 'light');
    expect(ifNullWithParameter(neverConstant('dark'), neverConstant('light')), 'dark');
  });

  test('non-null return after ??', () {
    expect(!isNotEmptyOrFalse(neverConstant(null)), true);
    expect(isNotEmptyOrFalse(neverConstant('')), false);
    expect(isNotEmptyOrFalse(neverConstant('text')), true);
  });

  test('nullable return when a different value is checked', () {
    expect(checkOtherValue(neverConstant(false), neverConstant('set')), null);
    expect(checkOtherValue(neverConstant(false), neverConstant(null)), 'other');
  });

  test('nullable return when one path skips ??', () {
    expect(optionalFallback(neverConstant('b'), neverConstant(true)), 'other');
    expect(optionalFallback(neverConstant('b'), neverConstant(false)), null);
  });

  test('shows -1 when the size is missing', () {
    expect(ifNullWithIntInText(neverConstant(null)), 'Size: -1');
    expect(ifNullWithIntInText(neverConstant('44620.1 KB')), 'Size: 44620.1 KB');
  });

  test('tells whether two numbers that can be missing are the same', () {
    expect(nullableIntEquality(443, 443), true);
    expect(nullableIntEquality(443, 53317), false);
    expect(nullableIntEquality(null, null), true);
    expect(nullableIntEquality(null, 443), false);
  });

  test('gives a number only when one is present', () {
    expect([nullableReturn(neverConstant(true)), nullableReturn(neverConstant(false))], [1, null]);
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
    expect(nullAwareAccess(neverConstant(null)), null);
    expect(nullAwareAccess(neverConstant('DCIM')), 4);
  });

  test('gives false for a setting that is turned off or has no value', () {
    expect(ifNullInConditionalExpression(neverConstant(true), neverConstant('dark')), 'dark');
    expect(ifNullInConditionalExpression(neverConstant(true), neverConstant(null)), false);
    expect(ifNullInConditionalExpression(neverConstant(false), neverConstant('dark')), false);
  });

  test('a path can be taken only once, and a file without a path gives "none"', () {
    expect(sameCallAfterNullCheck(ReceivedFile('LocalSend.apk', null, 'Pixel', '/Music')), null);
    expect(sameCallAfterNullCheck(ReceivedFile('LocalSend.apk', null, 'Pixel', null)), 'none');
  });

  test('null assertion on a field that was read before', () {
    expect(nullAssertionAfterNullAwareAccess(objectWithDefaultInField('light', 'The theme is light')), 'light: The theme is light');
    expect(nullAssertionAfterNullAwareAccess(ThemeDescription()..name = 'dark'), 'dark');
  });
}
