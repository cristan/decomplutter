import 'package:test/test.dart';
import 'package:testapp/features/async.dart';

void main() {
  test('gives the value that a timer sets later', () async {
    expect(await completer(53317), 53317);
  });

  test('await', () async {
    expect(await awaitTwice(443, 53317), 107520);
  });

  test('Future.then', () async {
    expect(await futureThen(443), 887);
  });

  test('Future.wait', () async {
    expect(await futureWait(443, 53317), [886, 106634]);
  });
}
