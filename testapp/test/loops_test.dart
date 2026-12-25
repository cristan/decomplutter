import 'package:test/test.dart';
import 'package:testapp/features/loops.dart';

void main() {
  test('adds up the numbers from 1 up to a limit', () {
    expect([forLoop(-1), forLoop(1), forLoop(443)], [0, 1, 98346]);
  });

  test('counts the digits of a number', () {
    expect([whileLoop(7), whileLoop(107), whileLoop(9223372036854775807)], [1, 3, 19]);
  });

  test('counts how often a number can be halved, dropping decimals, until it is zero or less', () {
    expect([doWhileLoop(-1), doWhileLoop(443)], [1, 9]);
  });

  test('adds up the numbers in a list', () {
    expect([forEachWithClosure([]), forEachWithClosure([-1]), forEachWithClosure([-1, 443, 53317])], [0, -1, 53759]);
  });
}
