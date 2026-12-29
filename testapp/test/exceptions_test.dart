import 'package:test/test.dart';
import 'package:testapp/features/exceptions.dart';

import 'never_constant.dart';

void main() {
  test('reads a number, or gives 0 for text that is no number', () {
    expect([tryCatch('53317'), tryCatch('1.18.1')], [53317, 0]);
  });

  test('counts the letters after a position, and throws when it is outside the text', () {
    expect([throwRangeError('LocalSend', null), throwRangeError('LocalSend', 5)], [9, 4]);
    expect(() => throwRangeError('LocalSend', 443), throwsA(predicate((error) => '$error' == 'RangeError: Invalid value: Not in inclusive range 0..9: 443')));
  });

  test('gives "none" when there is no text', () {
    expect([catchNullCheck('DCIM'), catchNullCheck(neverConstant(null))], ['DCIM', 'none']);
  });

  test('gives -1 for text that is no number', () {
    expect([catchSpecificType('53317'), catchSpecificType('1.18.1')], [53317, -1]);
  });

  test('gives another number for each kind of error', () {
    expect([catchSeveralTypes('53317'), catchSeveralTypes('1.18.1'), catchSeveralTypes('')], [53317, -1, -2]);
  });

  test('says that an error has a stack trace', () {
    expect([passCaughtStackTraceOn('53317'), passCaughtStackTraceOn('1.18.1')], [false, true]);
  });

  test('logs the text that it read, also when that is no number', () {
    final log = <String>[];
    expect(tryFinally(log, '53317'), 53317);
    expect(() => tryFinally(log, '1.18.1'), throwsA(predicate((error) => error is FormatException)));
    expect(log, ['parsed 53317', 'parsed 1.18.1']);
  });

  test('`finally` with a variable', () {
    final log = <String>[];
    expect(finallyWithVariable(log, ' 53317 '), 53317);
    expect(log, ['53317', '53317']);
  });

  test('return after finally', () {
    final log = <String>[];
    expect(lengthAfterFinally(log, '1.18.1'), 2);
  });

  test('a `catch` around a `try` where nothing throws', () async {
    expect(await catchWhereNothingThrows(), false);
  });

  test('finally', () {
    final log = <String>[];
    expect([returnInTryCatchFinally(log, '-1'), returnInTryCatchFinally(log, '53317'), returnInTryCatchFinally(log, '1.18.1')], ['negative', 'positive', 'invalid']);
    expect(log, ['-1', '53317', 'failed: FormatException: Invalid radix-10 number (at character 1)\n1.18.1\n^\n', '1.18.1']);
  });

  test('logs why text is no number, and passes the error on', () {
    final log = <String>[];
    expect(rethrowException(log, '53317'), 53317);
    expect(() => rethrowException(log, '1.18.1'), throwsA(predicate((error) => error is FormatException)));
    expect(log, ['failed: FormatException: Invalid radix-10 number (at character 1)\n1.18.1\n^\n']);
  });

  test('throws another error for text that is no number', () {
    expect(throwWithStackTrace('53317'), 53317);
    expect(() => throwWithStackTrace('1.18.1'), throwsA(predicate((error) => '$error' == 'Bad state: No number: 1.18.1')));
  });

  test('adds zeros up to a length, or none when that is no number', () {
    expect([tryBeforeLoop('443', '5'), tryBeforeLoop('443', '1.18.1')], ['00443', '443']);
  });

  test('code after `try`', () {
    final log = <String>[];
    expect([logAfterTry(log, '53317'), logAfterTry(log, '')], [53317, -1]);
    expect(log, ['53317']);
  });

  test('reads a decimal number, or else a hexadecimal one', () {
    expect([tryInLoop('53317'), tryInLoop('f8be958a')], [53317, 4173239690]);
    expect(() => tryInLoop('1.18.1'), throwsA(predicate((error) => error is FormatException)));
  });
}
