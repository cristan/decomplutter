import 'dart:async';
import 'dart:isolate';

import 'support.dart';

@neverInline
Future<int> fetchNumber(int value) async => value * 2;

@neverInline
Future<int> awaitCall(int value) async {
  final number = await fetchNumber(value);
  return number + 1;
}

@neverInline
Future<int> awaitTwice(int a, int b) async {
  final first = await fetchNumber(a);
  final second = await fetchNumber(b);
  return first + second;
}

@neverInline
Future<T> awaitGenericResult<T>(Future<T> Function() callback) async => await callback();

@neverInline
Future<void> asyncWithoutResult(List<int> log, int value) async {
  log.add(await fetchNumber(value));
}

@neverInline
Future<int> returnFutureWithoutAwait(int value) => fetchNumber(value);

@neverInline
Future<int> awaitInTryCatch(int value) async {
  try {
    return await fetchNumber(value);
  } catch (error) {
    return -1;
  }
}

@neverInline
Future<List<int>> futureWait(int a, int b) => Future.wait([fetchNumber(a), fetchNumber(b)]);

@neverInline
Future<int> futureThen(int value) => fetchNumber(value).then((number) => number + 1);

@neverInline
Future<String> futureValue(String text) => Future.value(text);

@neverInline
Future<void> futureDelayed(int milliseconds) => Future.delayed(Duration(milliseconds: milliseconds));

@neverInline
Future<int> completer(int value) {
  final completer = Completer<int>();
  Timer(const Duration(milliseconds: 10), () => completer.complete(value));
  return completer.future;
}

@neverInline
Stream<int> asyncGenerator(int count) async* {
  for (var index = 0; index < count; index++) {
    yield await fetchNumber(index);
  }
}

@neverInline
Future<int> awaitFor(Stream<int> numbers) async {
  var total = 0;
  await for (final number in numbers) {
    total += number;
  }
  return total;
}

@neverInline
Iterable<int> syncGenerator(int count) sync* {
  for (var index = 0; index < count; index++) {
    yield index * index;
  }
}

@neverInline
Iterable<int> syncGeneratorWithCapturedParameter(int port, String alias) sync* {
  use(() => alias = unknown());
  yield port;
  use(alias);
}

@neverInline
StreamSubscription<int> streamListen(Stream<int> numbers, List<int> received) =>
    numbers.listen((number) => received.add(number));

@neverInline
StreamSubscription<int> lateVariableCapturedByClosure(Stream<int> numbers) {
  late final StreamSubscription<int> subscription;
  subscription = numbers.listen((number) {
    if (number == 0) subscription.cancel();
  });
  return subscription;
}

@neverInline
Stream<int> streamController(List<int> numbers) {
  final controller = StreamController<int>();
  for (final number in numbers) {
    controller.add(number);
  }
  controller.close();
  return controller.stream;
}

@neverInline
Future<String> isolateRun(List<int> numbers) => Isolate.run(() => numbers.join(','));

@neverInline
Stream<String> streamMap(Stream<int> numbers) => numbers.where((number) => number > 0).map((number) => '$number');

@neverInline
Future<int> futureCatchError(int value) => fetchNumber(value).catchError((Object error) => -1);

@neverInline
Future<int> futureWhenComplete(List<String> log, int value) => fetchNumber(value).whenComplete(() => log.add('done'));

@neverInline
Iterable<int> syncGeneratorDelegating(int count) sync* {
  yield 0;
  yield* syncGenerator(count);
}

@entryPoint
void exerciseAsync() {
  use(awaitCall(unknown()));
  use(awaitTwice(unknown(), unknown()));
  use(awaitGenericResult<int>(unknown()));
  use(awaitGenericResult<String>(unknown()));
  use(asyncWithoutResult(unknown(), unknown()));
  use(returnFutureWithoutAwait(unknown()));
  use(awaitInTryCatch(unknown()));
  use(futureWait(unknown(), unknown()));
  use(futureThen(unknown()));
  use(futureValue(unknown()));
  use(futureDelayed(unknown()));
  use(completer(unknown()));
  use(asyncGenerator(unknown()));
  use(awaitFor(unknown()));
  use(syncGenerator(unknown()));
  use(syncGeneratorWithCapturedParameter(unknown(), unknown()));
  use(streamListen(unknown(), unknown()));
  use(lateVariableCapturedByClosure(unknown()));
  use(streamController(unknown()));
  use(isolateRun(unknown()));
  use(streamMap(unknown()));
  use(futureCatchError(unknown()));
  use(futureWhenComplete(unknown(), unknown()));
  use(syncGeneratorDelegating(unknown()));
}
