import 'package:test/test.dart';
import 'package:testapp/features/math.dart';

import 'never_constant.dart';

void main() {
  test('large even integer arguments', () {
    expect(checkTimestamp(-8640000000000000000), -8640000000000000000);
    expect(checkTimestamp(8640000000000000000), 8640000000000000000);
    expect(() => checkTimestamp(-8640000000000000001), throwsA(isA<RangeError>()));
  });

  test('constant that is a double on one path and an int on the other', () {
    expect(timesDoubleOrInt(0.5, neverConstant(true)), 0.45);
    expect(timesDoubleOrInt(0.5, neverConstant(false)), 0.5);
  });

  test('toDouble of an int that is stored as an object', () {
    expect([percentageAdded(0.5, 0), percentageAdded(0.5, 10), percentageAdded(0.5, 101)], [0.5, 0.6, 1]);
  });

  test('tells whether a number is less than another', () {
    expect(intLessThan(443, 53317), true);
    expect(intLessThan(53317, 443), false);
    expect(intLessThan(443, 443), false);
  });

  test('tells whether a text is a number', () {
    expect(tryParseInt('53317') == null, false);
    expect(tryParseInt('LocalSend') == null, true);
  });

  test('reads a decimal number with a space before it', () {
    expect([tryParseDouble(' 52.25'), tryParseDouble('LocalSend')], [52.25, null]);
  });

  test('calculates with decimals', () {
    expect(doubleAddition(0.1, 0.2), 0.30000000000000004);
    expect(doubleWithConstants(-0.1), -0.4);
    expect(intPlusDouble(443, -0.1), 442.9);
  });

  test('gives infinity for a division by zero, unless both are zero', () {
    expect(doubleDivision(1.0, 0.0), double.infinity);
    expect(doubleDivision(1.0, -0.0), double.negativeInfinity);
    expect(doubleDivision(0.0, 0.0).isNaN, true);
  });

  test('takes the minus sign off a number', () {
    expect(doubleAbs(-0.1), 0.1);
    expect(doubleAbs(0.1), 0.1);
    // 0.0 equals -0.0, but 1 divided by them gives infinity and negative infinity.
    expect(1 / doubleAbs(-0.0), double.infinity);
  });

  test('turns a positive number negative, and zero into negative zero', () {
    expect(doubleNegation(0.1), -0.1);
    expect(1 / doubleNegation(0.0), double.negativeInfinity);
  });

  test('tells whether a decimal is less than another', () {
    expect(doubleLessThan(-0.1, 0.1), true);
    expect(doubleLessThan(0.1, -0.1), false);
    expect(doubleLessThan(-0.0, 0.0), false);
  });

  test('finds nothing less than a result that is not a number, or the other way around', () {
    expect(doubleLessThan(double.nan, 0.1), false);
    expect(doubleLessThan(0.1, double.nan), false);
  });

  test('keeps a number between 0 and 100', () {
    expect(intClamp(-1), 0);
    expect(intClamp(1), 1);
    expect(intClamp(53317), 100);
  });

  test('subtracts the second number from the first', () {
    expect([intSubtraction(443, 53317)], [-52874]);
  });

  test('divides whole numbers and drops the rest, but refuses to divide by zero', () {
    expect([intTruncatingDivision(53317, 443), intTruncatingDivision(-53317, 443)], [120, -120]);
    expect(() => intTruncatingDivision(53317, 0), throwsA(predicate((error) => '$error' == 'IntegerDivisionByZeroException')));
  });

  test('gives a rest that is never negative with %, and one with the sign of the number with remainder', () {
    expect([intModulo(-53317, 443), intModulo(-53317, -443), intModulo(53317, 443)], [286, 286, 157]);
    expect([intRemainder(-53317, 443), intRemainder(53317, 443)], [-157, 157]);
    expect([centsWithoutEuros(53317), centsWithoutEuros(-53317)], [17, 83]);
  });

  test('adds a pause to how long sending a file takes', () {
    expect([secondsToSendAfterPause(53317, 443, 0.1)], [121.1]);
  });

  test('switches whether the group of a file may write to it', () {
    expect([permissionsWithGroupWriteSwitched(33261, 4096), permissionsWithGroupWriteSwitched(33277, 4096)], [509, 493]);
  });

  test('moves all bits out of a number when shifting by more than 63, and refuses a negative shift', () {
    expect([shiftLeft(443, 3), shiftLeft(443, 65)], [3544, 0]);
    expect([shiftRight(-443, 3), shiftRight(-443, 65)], [-56, -1]);
    expect([unsignedShiftRight(-443, 3), unsignedShiftRight(-443, 65)], [2305843009213693896, 0]);
    expect(() => shiftLeft(443, -3), throwsA(isA<ArgumentError>()));
  });

  test('gives the lowest whole number when adding 1 to the highest', () {
    expect([intAddition(9223372036854775807, 1)], [-9223372036854775808]);
  });

  test('gives the angle of a point left of the origin', () {
    expect(mathAtan2(0.5, -0.5), 2.356194490192345);
    expect(mathAtan2(-0.5, -0.5), -2.356194490192345);
    expect(mathAtan2(-0.0, -0.5), -3.141592653589793);
  });

  test('gives the sine of a negative angle', () {
    expect(mathSin(-0.5), -0.479425538604203);
  });

  test('gives the square root, which a negative number does not have', () {
    expect(mathSqrt(0.25), 0.5);
    expect(mathSqrt(-0.5).isNaN, true);
  });

  test('gives the larger of two numbers, or no number when one is missing', () {
    expect(mathMax(-0.5, 0.5), 0.5);
    expect(mathMax(0.5, -0.5), 0.5);
    expect(1 / mathMax(0.0, -0.0), double.infinity);
    expect(1 / mathMax(-0.0, 0.0), double.infinity);
    expect(mathMax(0.5, double.nan).isNaN, true);
  });

  test('makes room for each row of an image, and for one byte when it has no rows', () {
    expect(mathMaxWithConstant(3, 2), [0, 0, 0, 0, 0, 0]);
    expect(mathMaxWithConstant(3, 0), [0]);
  });

  test('gives a rest that is never negative, or no number when dividing by zero', () {
    expect(doubleModulo(-0.5, 360.0), 359.5);
    expect(doubleModulo(360.5, 360.0), 0.5);
    expect(doubleModulo(0.5, 0.0).isNaN, true);
  });

  test('gives how many times a number fits in another, without the rest', () {
    expect([doubleTruncatingDivision(360.5, 0.5), doubleTruncatingDivision(-0.5, 360.0), doubleTruncatingDivision(3000000000.5, 0.5)], [721, 0, 6000000001]);
  });

  test('adds two numbers, whole or not', () {
    expect([numAddition(443, 80), numAddition(443, -0.1)], [523, 442.9]);
  });

  test('adds a decimal to a number that is whole or a decimal', () {
    expect([numPlusDouble(443, -0.1), numPlusDouble(0.1, 0.2)], [442.9, 0.30000000000000004]);
  });

  test('gives a decimal back, and zero for a text', () {
    expect([doubleOrZero(neverConstant('LocalSend')), doubleOrZero(-0.1)], [0.0, -0.1]);
  });

  test('drops the decimals of a number, and gives zero for a text', () {
    expect([numToIntOrZero(neverConstant('LocalSend')), numToIntOrZero(360.5)], [0, 360]);
  });

  test('accepts a decimal, and refuses a text', () {
    expect(castToDouble(-0.1), -0.1);
    expect(() => castToDouble('LocalSend'), throwsA(isA<TypeError>()));
  });

  test('replaces a negative decimal by the default', () {
    expect([defaultForNegativeDouble(-0.1), defaultForNegativeDouble(0.1)], [0.25, 0.1]);
  });

  test('rounds to the nearest whole number, and halves away from zero', () {
    expect([doubleRound(0.5), doubleRound(-0.5), doubleRound(-1.4), doubleRound(3000000000.5)], [1, -1, -1, 3000000001]);
  });

  test('writes a calculation with a double after a call', () {
    expect(doubleRoundAfterCall(120.0, true), 4);
  });

  test('rounds down', () {
    expect([doubleFloor(0.5), doubleFloor(-0.5), doubleFloor(-3000000000.5)], [0, -1, -3000000001]);
  });

  test('rounds up', () {
    expect([doubleCeil(0.5), doubleCeil(-0.5), doubleCeil(3000000000.5)], [1, 0, 3000000001]);
  });

  test('drops the digits after the decimal point', () {
    expect([doubleToInt(0.5), doubleToInt(-1.5), doubleToInt(3000000000.5)], [0, -1, 3000000000]);
  });

  test('gives how much red a color has', () {
    expect([redOfColor(0xffdbe4e6), redOfColor(0xff009688)], [219, 0]);
  });

  test('makes a color of red, green and blue', () {
    expect([colorFromRgb(0, 150, 136)], [0xff009688]);
  });

  test('tells whether a color is blue', () {
    expect(isBlue(0x0000ff), true);
    expect(isBlue(0x00ff00), false);
  });

  test('tells whether any of several flags is set', () {
    expect(hasAnyFlagOf30(16), true);
    expect(hasAnyFlagOf30(1), false);
  });

  test('puts the 24 bits of a number in the opposite order', () {
    expect(reverseBits24(0x864cfb), 0xdf3261);
    expect(reverseBits24(0xdf3261), 0x864cfb);
  });

  test('starts again from zero when a sum is too large for 32 bits', () {
    expect([add32(443, 53317), add32(0xefcdab89, 0x98badcfe)], [53760, 0x88888887]);
  });

  test('moves the first bits of a number to its end', () {
    expect([rotateLeft32By7(0xefcdab89)], [0xe6d5c4f7]);
  });

  test('calculates the same checksum for a text as other programs do', () {
    // The letters of `foobar`, with the first in the lowest byte.
    expect(fnv1aHashIn32Bits(0x7261626f6f66, 48), 0x72ad2699);
  });

  test('combines hashes into one of at most 29 bits', () {
    expect([combineHashes(0, 53317), combineHashes(55370708, 443), combineHashes(-1, 0)], [55370708, 381201673, 528483344]);
  });

  test('even int argument of an SDK function', () {
    expect(bigIntFromEvenNumbers().toString(), '260000');
  });

  test('toInt of a BigInt', () {
    expect(bigIntToInt(neverConstant(BigInt.from(53317))), 53317);
  });
}
