import 'package:test/test.dart';
import 'package:testapp/features/conditions.dart';

import 'hidden_from_compiler.dart';

void main() {
  test('is only true when both sides are true', () {
    expect(logicalAnd(hiddenFromCompiler(true), hiddenFromCompiler(true)), true);
    expect(logicalAnd(hiddenFromCompiler(true), hiddenFromCompiler(false)), false);
    expect(logicalAnd(hiddenFromCompiler(false), hiddenFromCompiler(true)), false);
  });

  test('is true when at least one side is true', () {
    expect(logicalOr(hiddenFromCompiler(false), hiddenFromCompiler(true)), true);
    expect(logicalOr(hiddenFromCompiler(true), hiddenFromCompiler(false)), true);
    expect(logicalOr(hiddenFromCompiler(false), hiddenFromCompiler(false)), false);
  });

  test('tells whether a flag inside a number is on', () {
    expect([ifFlagIsSet(17), ifFlagIsSet(15), ifFlagIsSet(-1), ifFlagIsSet(-17)], ['set', 'not set', 'set', 'not set']);
  });

  test('says "not found" for the index -1', () {
    expect([ifIndexIsFound(-1), ifIndexIsFound(1), ifIndexIsFound(-3)], ['not found', 'found', 'found']);
  });

  test('puts a latitude below -90 outside the map', () {
    expect([ifBelowNegativeNumber(-91), ifBelowNegativeNumber(-89), ifBelowNegativeNumber(91)], ['outside the map', 'on the map', 'on the map']);
  });

  test('gives 21 for large and 13 for small', () {
    expect(choiceBetweenNumbers(hiddenFromCompiler(true)), [21]);
    expect(choiceBetweenNumbers(hiddenFromCompiler(false)), [13]);
  });

  test('leaves out the last name once the list has more than one', () {
    expect(ifWithCallsAndLogicalOperators([], hiddenFromCompiler(true), hiddenFromCompiler(true)), 'first, last, more than one');
    expect(ifWithCallsAndLogicalOperators(['Documents'], hiddenFromCompiler(true), hiddenFromCompiler(true)), 'Documents, first, more than one');
    expect(ifWithCallsAndLogicalOperators([], hiddenFromCompiler(true), hiddenFromCompiler(false)), 'first');
    expect(ifWithCallsAndLogicalOperators([], hiddenFromCompiler(false), hiddenFromCompiler(true)), 'last');
    expect(ifWithCallsAndLogicalOperators(['Documents'], hiddenFromCompiler(false), hiddenFromCompiler(false)), 'Documents');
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
    expect(switchOnString(hiddenFromCompiler('KB')) == 1000, true);
    expect(switchOnString(hiddenFromCompiler('MB')) == 1000000, true);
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
    expect(conditionalExpressionWithCall(['Pictures'], hiddenFromCompiler(true)), 'true: Pictures, Documents');
    expect(conditionalExpressionWithCall(['Pictures'], hiddenFromCompiler(false)), 'false: Pictures');
  });

  test('gives the distance from a number to zero', () {
    expect([ifWithoutElse(-17), ifWithoutElse(0), ifWithoutElse(42)], [17, 0, 42]);
  });

  test('gives a setting as it is, or false when it is not set', () {
    expect(conditionalExpressionTestedAsBool(hiddenFromCompiler(true), hiddenFromCompiler('dark')), 'dark');
    expect(conditionalExpressionTestedAsBool(hiddenFromCompiler(true), hiddenFromCompiler(true)), true);
    expect(conditionalExpressionTestedAsBool(hiddenFromCompiler(false), hiddenFromCompiler('dark')), false);
  });

  test('calls a number from 1 to 9 a digit', () {
    expect([switchExpressionWithRanges(-1), switchExpressionWithRanges(0)], ['negative', 'zero']);
    expect([switchExpressionWithRanges(1), switchExpressionWithRanges(9), switchExpressionWithRanges(10)], ['digit', 'digit', 'large']);
  });
}
