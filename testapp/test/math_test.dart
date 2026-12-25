import 'package:test/test.dart';
import 'package:testapp/features/math.dart';

void main() {
  test('tells whether a number is less than another', () {
    expect(intLessThan(443, 53317), true);
    expect(intLessThan(53317, 443), false);
    expect(intLessThan(443, 443), false);
  });

  test('tells whether a text is a number', () {
    expect(tryParseInt('53317') == null, false);
    expect(tryParseInt('LocalSend') == null, true);
  });

  test('calculates with decimals', () {
    expect(doubleAddition(0.1, 0.2), 0.30000000000000004);
    expect(doubleWithConstants(-0.1), -0.4);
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
    expect(intClamp(-1) == 0, true);
    expect(intClamp(1) == 1, true);
    expect(intClamp(53317) == 100, true);
  });

  test('subtracts the second number from the first', () {
    expect([intSubtraction(443, 53317)], [-52874]);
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

  test('gives a rest that is never negative, or no number when dividing by zero', () {
    expect(doubleModulo(-0.5, 360.0), 359.5);
    expect(doubleModulo(360.5, 360.0), 0.5);
    expect(doubleModulo(0.5, 0.0).isNaN, true);
  });
}
