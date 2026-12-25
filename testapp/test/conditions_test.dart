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
  });
}
