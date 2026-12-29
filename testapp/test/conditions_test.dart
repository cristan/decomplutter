import 'package:test/test.dart';
import 'package:testapp/features/conditions.dart';

import 'never_constant.dart';

void main() {
  test('is only true when both sides are true', () {
    expect(logicalAnd(neverConstant(true), neverConstant(true)), true);
    expect(logicalAnd(neverConstant(true), neverConstant(false)), false);
    expect(logicalAnd(neverConstant(false), neverConstant(true)), false);
  });

  test('is true when at least one side is true', () {
    expect(logicalOr(neverConstant(false), neverConstant(true)), true);
    expect(logicalOr(neverConstant(true), neverConstant(false)), true);
    expect(logicalOr(neverConstant(false), neverConstant(false)), false);
  });

  test('tells whether a flag inside a number is on', () {
    expect([ifFlagIsSet(17), ifFlagIsSet(15), ifFlagIsSet(-1), ifFlagIsSet(-17)], ['set', 'not set', 'set', 'not set']);
  });

  test('takes away the right of the group to write to a file, and keeps the rest of its mode', () {
    expect([fileModeWithoutGroupWrite('100775'), fileModeWithoutGroupWrite('100755')], [33261, 33261]);
  });

  test('says "not found" for the index -1', () {
    expect([ifIndexIsFound(-1), ifIndexIsFound(1), ifIndexIsFound(-3)], ['not found', 'found', 'found']);
  });

  test('puts a latitude below -90 outside the map', () {
    expect([ifBelowNegativeNumber(-91), ifBelowNegativeNumber(-89), ifBelowNegativeNumber(91)], ['outside the map', 'on the map', 'on the map']);
  });

  test('gives 21 for large and 13 for small', () {
    expect(choiceBetweenNumbers(neverConstant(true)), [21]);
    expect(choiceBetweenNumbers(neverConstant(false)), [13]);
  });

  test('leaves out the last name once the list has more than one', () {
    expect(ifWithCallsAndLogicalOperators([], neverConstant(true), neverConstant(true)), 'first, last, more than one');
    expect(ifWithCallsAndLogicalOperators(['Documents'], neverConstant(true), neverConstant(true)), 'Documents, first, more than one');
    expect(ifWithCallsAndLogicalOperators([], neverConstant(true), neverConstant(false)), 'first');
    expect(ifWithCallsAndLogicalOperators([], neverConstant(false), neverConstant(true)), 'last');
    expect(ifWithCallsAndLogicalOperators(['Documents'], neverConstant(false), neverConstant(false)), 'Documents');
  });

  test('tells whether a number is in a range, including its ends', () {
    expect([isInRange(443, 443, 53317), isInRange(53317, 443, 53317)], [true, true]);
    expect([isInRange(441, 443, 53317), isInRange(53319, 443, 53317)], [false, false]);
  });

  test('tells a negative number from a positive one', () {
    expect(ifElseChain(-1), 'negative');
    expect(ifElseChain(53317), 'positive');
  });

  test('counts the bytes in a unit', () {
    expect(switchOnString(neverConstant('KB')), 1000);
    expect(switchOnString(neverConstant('MB')), 1000000);
  });

  test('describes a day of the week', () {
    expect(switchOnInt(1), 'Monday');
    expect(switchOnInt(2), 'Tuesday');
    expect(switchOnInt(3), 'Midweek');
    expect(switchOnInt(6), 'Weekend');
    expect(switchOnInt(7), 'Weekend');
    expect(switchOnInt(8), 'Midweek');
  });

  test('only adds a name that is new', () {
    expect(conditionalExpressionWithCall(['Pictures'], neverConstant(true)), 'true: Pictures, Documents');
    expect(conditionalExpressionWithCall(['Pictures'], neverConstant(false)), 'false: Pictures');
  });

  test('gives the distance from a number to zero', () {
    expect([ifWithoutElse(-17), ifWithoutElse(0), ifWithoutElse(42)], [17, 0, 42]);
  });

  test('gives a setting as it is, or false when it is not set', () {
    expect(conditionalExpressionTestedAsBool(neverConstant(true), neverConstant('dark')), 'dark');
    expect(conditionalExpressionTestedAsBool(neverConstant(true), neverConstant(true)), true);
    expect(conditionalExpressionTestedAsBool(neverConstant(false), neverConstant('dark')), false);
  });

  test('calls a number from 1 to 9 a digit', () {
    expect([switchExpressionWithRanges(-1), switchExpressionWithRanges(0)], ['negative', 'zero']);
    expect([switchExpressionWithRanges(1), switchExpressionWithRanges(9), switchExpressionWithRanges(10)], ['digit', 'digit', 'large']);
  });

  test('names the error codes of a web view', () {
    expect([switchOnNegativeInts(-1), switchOnNegativeInts(-8), switchOnNegativeInts(-16)], ['unknown', 'timeout', 'unsafeResource']);
    expect(() => switchOnNegativeInts(-17), throwsA(predicate((error) => '$error' == 'Invalid argument(s): Could not find a WebResourceErrorType for error code: -17')));
  });

  test('names no tables for a database version that is too old', () {
    expect([switchInsideRangeCheck(1), switchInsideRangeCheck(2)], ['none', 'none']);
    expect([switchInsideRangeCheck(3), switchInsideRangeCheck(8), switchInsideRangeCheck(18)], ['covers', 'entry, metadata', 'none']);
  });

  test('choosing between an even and an odd number', () {
    expect(conditionalExpression(neverConstant(true), 500, 53317), 500);
    expect(conditionalExpression(neverConstant(false), 500, 53317), 53317);
  });

  test('comparison with a shifted number', () {
    expect([isLargeFile(511999), isLargeFile(512000)], [false, true]);
  });
}
