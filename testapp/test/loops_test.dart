import 'package:test/test.dart';
import 'package:testapp/features/loops.dart';
import 'package:testapp/features/support.dart';

void main() {
  test('adds up the numbers from 1 up to a limit', () {
    expect([forLoop(-1), forLoop(1), forLoop(443)], [0, 1, 98346]);
  });

  test('counts the digits of a number', () {
    expect([whileLoop(7), whileLoop(107), whileLoop(9223372036854775807)], [1, 3, 19]);
  });

  test('while loop after a while loop that changes the same variable', () {
    expect([whileLoopAfterWhileLoop(5), whileLoopAfterWhileLoop(-355), whileLoopAfterWhileLoop(355)], [false, false, true]);
  });

  test('counts how often a number can be halved, dropping decimals, until it is zero or less', () {
    expect([doWhileLoop(-1), doWhileLoop(443)], [1, 9]);
  });

  test('adds up the numbers in a list', () {
    expect([forEachWithClosure([]), forEachWithClosure([-1]), forEachWithClosure([-1, 443, 53317])], [0, -1, 53759]);
  });

  test('replaces each number by the total so far', () {
    expect(elementsChangedInLoop([]), []);
    expect(elementsChangedInLoop([443]), [443]);
    expect(elementsChangedInLoop([443, -1, 53317]), [443, 442, 53759]);
  });

  test('lists the numbers before the first negative one', () {
    expect(addInLoopUntilBreak([]), []);
    expect(addInLoopUntilBreak([-1, 443]), []);
    expect(addInLoopUntilBreak([443, 53317, -1]), ['443', '53317']);
    expect(addInLoopUntilBreak([443, 53317]), ['443', '53317']);
  });

  test('lists the numbers that divide a port', () {
    expect(addInSomeIterations(443), [1, 443]);
    expect(addInSomeIterations(80), [1, 2, 4, 5, 8, 10, 16, 20, 40, 80]);
  });

  test('recognizes reading an element of a list', () {
    expect(breakOutOfNestedLoops([[443], [80, 53317]], 53317), '1,1');
    expect(breakOutOfNestedLoops([[443], [80, 53317]], -1), 'none');
  });

  test('gives each row one number more than the row before', () {
    expect(newListInLoop(3), [
      [1],
      [1, 2],
      [1, 2, 3],
    ]);
  });

  test('keeps a list without negative numbers as it is', () {
    expect(listChangedDuringForIn([]), []);
    expect(listChangedDuringForIn([443, 53317]), [443, 53317]);
  });

  test('counts down to one, with the total at each step', () {
    setUnknownValues([2]);
    expect(forLoopFromCallResult(), ['2 of 2', '1 of 2']);
  });

  test('lists the tables that each upgrade of a database changes', () {
    expect(switchInLoop(8, 12), '8: entry, metadata\n10: entry, vaults\n11: dynamicAlbums\n');
    expect(switchInLoop(17, 19), '17: entry, metadata\n');
    expect(switchInLoop(5, 8), 'all');
  });

  test('gives the first hexadecimal digit of a port', () {
    expect([switchThatEndsLoop(443), switchThatEndsLoop(53317)], ['1', 'D']);
  });
}
