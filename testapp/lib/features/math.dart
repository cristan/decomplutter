import 'dart:math' as math;
import 'dart:math' show Random;

import 'support.dart';

@neverInline
int intAddition(int a, int b) => a + b;

@neverInline
int intSubtraction(int a, int b) => a - b;

@neverInline
int intMultiplication(int a, int b) => a * b;

@neverInline
double intDivision(int a, int b) => a / b;

@neverInline
int intTruncatingDivision(int a, int b) => a ~/ b;

@neverInline
int intModulo(int a, int b) => a % b;

@neverInline
int intRemainder(int a, int b) => a.remainder(b);

@neverInline
int intNegation(int a) => -a;

@neverInline
int intWithConstants(int a) => a * 3 + 7;

@neverInline
double doubleAddition(double a, double b) => a + b;

@neverInline
double doubleSubtraction(double a, double b) => a - b;

@neverInline
double doubleMultiplication(double a, double b) => a * b;

@neverInline
double doubleDivision(double a, double b) => a / b;

@neverInline
int doubleTruncatingDivision(double a, double b) => a ~/ b;

@neverInline
double doubleModulo(double a, double b) => a % b;

@neverInline
double doubleNegation(double a) => -a;

@neverInline
double doubleWithConstants(double a) => a * 1.5 - 0.25;

@neverInline
double intPlusDouble(int a, double b) => a + b;

@neverInline
double numPlusDouble(num a, double b) => a + b;

@neverInline
num numAddition(num a, num b) => a + b;

@neverInline
bool intLessThan(int a, int b) => a < b;

@neverInline
bool intLessThanOrEqual(int a, int b) => a <= b;

@neverInline
bool intGreaterThan(int a, int b) => a > b;

@neverInline
bool intGreaterThanOrEqual(int a, int b) => a >= b;

@neverInline
bool intEquals(int a, int b) => a == b;

@neverInline
bool intNotEquals(int a, int b) => a != b;

@neverInline
bool doubleLessThan(double a, double b) => a < b;

@neverInline
bool doubleEquals(double a, double b) => a == b;

@neverInline
int intCompareTo(int a, int b) => a.compareTo(b);

@neverInline
int bitwiseAnd(int a, int b) => a & b;

@neverInline
int bitwiseOr(int a, int b) => a | b;

@neverInline
int bitwiseXor(int a, int b) => a ^ b;

@neverInline
int bitwiseNot(int a) => ~a;

@neverInline
int shiftLeft(int a, int bits) => a << bits;

@neverInline
int shiftRight(int a, int bits) => a >> bits;

@neverInline
int unsignedShiftRight(int a, int bits) => a >>> bits;

@neverInline
int lowByte(int a) => a & 0xff;

@neverInline
int redOfColor(int argb) => (argb >> 16) & 0xff;

@neverInline
int colorFromRgb(int red, int green, int blue) => 0xff << 24 | (red & 0xff) << 16 | (green & 0xff) << 8 | blue & 0xff;

@neverInline
bool isBlue(Object rgb) => rgb is int && rgb & 0xffffffff == 0x0000ff;

@neverInline
bool hasAnyFlagOf30(int flags) => flags & 30 != 0;

@neverInline
int add32(int x, int y) => (x + y) & 0xffffffff;

@neverInline
int rotateLeft32By7(int value) => ((value << 7) | ((value & 0xffffffff) >> 25)) & 0xffffffff;

@neverInline
int combineHashes(int hash, int value) {
  hash = 0x1fffffff & (hash + value);
  hash = 0x1fffffff & (hash + ((0x0007ffff & hash) << 10));
  return hash ^ (hash >> 6);
}

@neverInline
double intToDouble(int a) => a.toDouble();

@neverInline
double castToDouble(Object a) => a as double;

// Never called with an int, so the compiled code reads a double after the check.
@neverInline
int numToIntOrZero(Object a) => a is num ? a.toInt() : 0;

@neverInline
double doubleOrZero(Object a) => a is double ? a : 0.0;

@neverInline
double? doubleUnlessNegative(double a) => a < 0.0 ? null : a;

@neverInline
double doubleWithDefault(double? a) => a ?? 0.25;

@neverInline
double defaultForNegativeDouble(double a) => doubleWithDefault(doubleUnlessNegative(a));

@neverInline
int doubleToInt(double a) => a.toInt();

@neverInline
int doubleRound(double a) => a.round();

@neverInline
int doubleFloor(double a) => a.floor();

@neverInline
int doubleCeil(double a) => a.ceil();

@neverInline
int doubleTruncate(double a) => a.truncate();

@neverInline
int intAbs(int a) => a.abs();

@neverInline
double doubleAbs(double a) => a.abs();

@neverInline
int intClamp(int a) => a.clamp(0, 100);

@neverInline
double doubleClamp(double a) => a.clamp(0.0, 1.0);

@neverInline
bool intIsEven(int a) => a.isEven;

@neverInline
bool doubleIsNaN(double a) => a.isNaN;

@neverInline
int parseInt(String text) => int.parse(text);

@neverInline
int? tryParseInt(String text) => int.tryParse(text);

@neverInline
double? tryParseDouble(String text) => double.tryParse(text.trim());

@neverInline
double parseDouble(String text) => double.parse(text);

@neverInline
String doubleToStringAsFixed(double a) => a.toStringAsFixed(2);

@neverInline
String intToHex(int a) => a.toRadixString(16);

@neverInline
int mathMin(int a, int b) => math.min(a, b);

@neverInline
double mathMax(double a, double b) => math.max(a, b);

@neverInline
double mathSqrt(double a) => math.sqrt(a);

@neverInline
num mathPow(num a, num exponent) => math.pow(a, exponent);

@neverInline
double mathSin(double radians) => math.sin(radians);

@neverInline
double mathAtan2(double y, double x) => math.atan2(y, x);

@neverInline
BigInt bigIntMultiplication(String a, String b) => BigInt.parse(a) * BigInt.parse(b);

@neverInline
int randomInt(int seed, int max) => Random(seed).nextInt(max);

@entryPoint
void exerciseMath() {
  use(intAddition(unknown(), unknown()));
  use(intSubtraction(unknown(), unknown()));
  use(intMultiplication(unknown(), unknown()));
  use(intDivision(unknown(), unknown()));
  use(intTruncatingDivision(unknown(), unknown()));
  use(intModulo(unknown(), unknown()));
  use(intRemainder(unknown(), unknown()));
  use(intNegation(unknown()));
  use(intWithConstants(unknown()));
  use(doubleAddition(unknown(), unknown()));
  use(doubleSubtraction(unknown(), unknown()));
  use(doubleMultiplication(unknown(), unknown()));
  use(doubleDivision(unknown(), unknown()));
  use(doubleTruncatingDivision(unknown(), unknown()));
  use(doubleModulo(unknown(), unknown()));
  use(doubleNegation(unknown()));
  use(doubleWithConstants(unknown()));
  use(intPlusDouble(unknown(), unknown()));
  use(numPlusDouble(unknown(), unknown()));
  use(numAddition(unknown(), unknown()));
  use(intLessThan(unknown(), unknown()));
  use(intLessThanOrEqual(unknown(), unknown()));
  use(intGreaterThan(unknown(), unknown()));
  use(intGreaterThanOrEqual(unknown(), unknown()));
  use(intEquals(unknown(), unknown()));
  use(intNotEquals(unknown(), unknown()));
  use(doubleLessThan(unknown(), unknown()));
  use(doubleEquals(unknown(), unknown()));
  use(intCompareTo(unknown(), unknown()));
  use(bitwiseAnd(unknown(), unknown()));
  use(bitwiseOr(unknown(), unknown()));
  use(bitwiseXor(unknown(), unknown()));
  use(bitwiseNot(unknown()));
  use(shiftLeft(unknown(), unknown()));
  use(shiftRight(unknown(), unknown()));
  use(unsignedShiftRight(unknown(), unknown()));
  use(lowByte(unknown()));
  use(redOfColor(unknown()));
  use(colorFromRgb(unknown(), unknown(), unknown()));
  use(isBlue(unknown()));
  use(hasAnyFlagOf30(unknown()));
  use(add32(unknown(), unknown()));
  use(rotateLeft32By7(unknown()));
  use(combineHashes(unknown(), unknown()));
  use(intToDouble(unknown()));
  use(castToDouble(unknown()));
  use(numToIntOrZero(unknown<double>()));
  use(numToIntOrZero(unknown<String>()));
  use(doubleOrZero(unknown()));
  use(doubleUnlessNegative(unknown()));
  use(doubleWithDefault(unknown()));
  use(defaultForNegativeDouble(unknown()));
  use(doubleToInt(unknown()));
  use(doubleRound(unknown()));
  use(doubleFloor(unknown()));
  use(doubleCeil(unknown()));
  use(doubleTruncate(unknown()));
  use(intAbs(unknown()));
  use(doubleAbs(unknown()));
  use(intClamp(unknown()));
  use(doubleClamp(unknown()));
  use(intIsEven(unknown()));
  use(doubleIsNaN(unknown()));
  use(parseInt(unknown()));
  use(tryParseInt(unknown()));
  use(tryParseDouble(unknown()));
  use(parseDouble(unknown()));
  use(doubleToStringAsFixed(unknown()));
  use(intToHex(unknown()));
  use(mathMin(unknown(), unknown()));
  use(mathMax(unknown(), unknown()));
  use(mathSqrt(unknown()));
  use(mathPow(unknown(), unknown()));
  use(mathSin(unknown()));
  use(mathAtan2(unknown(), unknown()));
  use(bigIntMultiplication(unknown(), unknown()));
  use(randomInt(unknown(), unknown()));
}
