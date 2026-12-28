import 'package:test/test.dart';
import 'package:testapp/features/async.dart';

void main() {
  test('gives the value that a timer sets later', () async {
    expect(await completer(53317), 53317);
  });

  test('await', () async {
    expect(await awaitTwice(443, 53317), 107520);
  });

  test('waiting for a number gives a number, not just any value', () async {
    final number = awaitGenericResult<int>(() => fetchNumber(443));
    expect(number, isA<Future<int>>());
    expect(await number, 886);
  });

  test('Future.then', () async {
    expect(await futureThen(443), 887);
  });

  test('Future.wait', () async {
    expect(await futureWait(443, 53317), [886, 106634]);
  });
}
