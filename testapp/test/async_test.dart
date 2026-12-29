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

  test('constant number that an async function returns', () async {
    expect(await awaitInTryCatch(fetchNumber(443)), 886);
    expect(await awaitInTryCatch(Future.error(const FormatException())), -1);
  });

  test('writes a call before the try that awaits its result', () async {
    expect(await awaitInTryAfterCall(443), 886);
  });

  test('Future.then', () async {
    expect(await futureThen(443), 887);
  });

  test('Future.wait', () async {
    expect(await futureWait(443, 53317), [886, 106634]);
  });

  test('await for', () async {
    expect(await awaitFor(Stream.fromFutures([fetchNumber(443), fetchNumber(53317)])), 107520);
  });

  test('break in an await for', () async {
    expect(await breakFromAwaitFor(Stream.fromFutures([fetchNumber(443), fetchNumber(53317), fetchNumber(443)]), 1024), 886);
  });

  test('continue in an await for', () async {
    expect(await continueInAwaitFor(Stream.fromFutures([fetchNumber(443), fetchNumber(0), fetchNumber(53317)])), 215040);
  });

  test('return in an await for', () async {
    expect(await returnFromAwaitFor(Stream.fromFutures([fetchNumber(443), fetchNumber(53317)]), 1024), 106634);
  });

  test('return without a value in an await for', () async {
    final received = <int>[];
    await returnWithoutValueFromAwaitFor(Stream.fromFutures([fetchNumber(443), fetchNumber(0), fetchNumber(53317)]), received);
    expect(received, [886]);
  });

  test('leaving an await for from a loop inside it', () async {
    expect(await breakFromAwaitForInInnerLoop(Stream.fromIterable([443, 53317, 80]), 1000), 53513249);
  });

  test('a call after an await for with a break', () async {
    final received = <int>[];
    await callAfterBreakFromAwaitFor(Stream.fromFutures([fetchNumber(443), fetchNumber(0), fetchNumber(53317)]), received);
    expect(received, [886, -1]);
  });

  test('await for over doubles', () async {
    final received = <double>[];
    await awaitForOverDoubles(Stream.fromFutures([fetchNumber(443), fetchNumber(53317)]).map((sent) => sent / 106634), received);
    expect(received, [1.0]);
  });

  test('a closure that keeps the event of its own round of an await for', () async {
    final readers = <int Function()>[];
    await awaitForWithCapturedEvent(Stream.fromFutures([fetchNumber(443), fetchNumber(53317)]), readers);
    expect([for (final reader in readers) reader()], [886, 106634]);
  });

  test('catching an error of the stream of an await for', () async {
    expect(await awaitForInTryCatch(Stream.fromFutures([fetchNumber(443), fetchNumber(53317)])), 107520);
    final failing = returnFromAwaitFor(Stream.fromFutures([fetchNumber(443)]), 1024);
    expect(await awaitForInTryCatch(Stream.fromFutures([fetchNumber(443), failing])), -1);
  });

  test('deferred import', () async {
    expect(await deferredImport(), 'Online, Naam, Apparaatnaam');
  });
}
