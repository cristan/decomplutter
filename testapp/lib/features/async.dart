import 'dart:async';
import 'dart:isolate';

import 'classes.dart' deferred as classes;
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
Future<String?> nameOfPort(int port) async => port == 53317 ? 'LocalSend' : null;

@neverInline
String greet(String name) => 'Hello $name';

@neverInline
Future<String> awaitedResultAsArgument(int port) async {
  final name = await nameOfPort(port);
  if (name == null) {
    return 'none';
  }
  return greet(name);
}

@neverInline
Future<int> awaitInTryCatch(Future<int> number) async {
  try {
    return await number;
  } catch (error) {
    return -1;
  }
}

@neverInline
Future<int> awaitInTryAfterCall(int value) async {
  final number = fetchNumber(value);
  try {
    return await number;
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
Future<int> breakFromAwaitFor(Stream<int> numbers, int limit) async {
  var total = 0;
  await for (final number in numbers) {
    if (number > limit) break;
    total += number;
  }
  return total;
}

@neverInline
Future<int> continueInAwaitFor(Stream<int> numbers) async {
  var total = 0;
  await for (final number in numbers) {
    if (number == 0) continue;
    total += await fetchNumber(number);
  }
  return total;
}

@neverInline
Future<int> returnFromAwaitFor(Stream<int> numbers, int limit) async {
  await for (final number in numbers) {
    if (number > limit) return number;
  }
  throw StateError('No number above $limit');
}

@neverInline
Future<void> returnWithoutValueFromAwaitFor(Stream<int> numbers, List<int> received) async {
  await for (final number in numbers) {
    if (number == 0) return;
    received.add(number);
  }
  received.add(-1);
}

@neverInline
Future<int> breakFromAwaitForInInnerLoop(Stream<int> numbers, int limit) async {
  var total = 0;
  loop:
  await for (final number in numbers) {
    for (var index = 0; index < number; index++) {
      if (index == limit) break loop;
      total += number;
    }
  }
  return total;
}

@neverInline
Future<void> callAfterBreakFromAwaitFor(Stream<int> numbers, List<int> received) async {
  await for (final number in numbers) {
    if (number == 0) break;
    received.add(number);
  }
  received.add(-1);
}

@neverInline
Future<void> awaitForOverDoubles(Stream<double> fractions, List<double> received) async {
  await for (final fraction in fractions) {
    if (fraction > 0.5) received.add(fraction);
  }
}

@neverInline
Future<void> awaitForOverLists<T>(Stream<List<T>> lists, List<List<T>> received) async {
  await for (final list in lists) {
    received.add(list);
  }
}

@neverInline
Future<void> awaitForWithCapturedEvent(Stream<int> numbers, List<int Function()> readers) async {
  await for (final number in numbers) {
    readers.add(() => number);
  }
}

@neverInline
Future<int> awaitForInTryCatch(Stream<int> numbers) async {
  var total = 0;
  try {
    await for (final number in numbers) {
      total += number;
    }
  } catch (error) {
    return -1;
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

@neverInline
Future<String> deferredImport() async {
  await classes.loadLibrary();
  return classes.gettersWithEqualCode(classes.DutchTranslations());
}

@neverInline
Iterable<int> syncGeneratorChangingCapturedParameter(int number, void Function(void Function()) run) sync* {
  run(() => number++);
  yield number;
}

@neverInline
Iterable<int> Function() syncGeneratorInClosure(int first, int limit) => () sync* {
  for (var number = first; number < limit; number++) {
    yield number;
  }
};

@neverInline
Stream<int> asyncGeneratorDelegating(Stream<int> numbers) async* {
  yield 0;
  yield* numbers;
}

@neverInline
Stream<int> yieldInAwaitFor(Stream<int> numbers, int limit) async* {
  await for (final number in numbers) {
    if (number > limit) return;
    yield number * 2;
  }
  yield limit;
}

@neverInline
Stream<int> yieldInTryCatch(Stream<int> numbers) async* {
  try {
    yield await numbers.first;
  } catch (error) {
    yield -1;
  }
}

@neverInline
Stream<int> yieldInTryFinally(int value, List<int> log) async* {
  try {
    yield await fetchNumber(value);
  } finally {
    log.add(value);
  }
}

@entryPoint
void exerciseAsync() {
  use(awaitCall(unknown()));
  use(awaitTwice(unknown(), unknown()));
  use(awaitGenericResult<int>(unknown()));
  use(awaitGenericResult<String>(unknown()));
  use(asyncWithoutResult(unknown(), unknown()));
  use(returnFutureWithoutAwait(unknown()));
  use(awaitedResultAsArgument(unknown()));
  use(awaitInTryCatch(unknown()));
  use(awaitInTryAfterCall(unknown()));
  use(futureWait(unknown(), unknown()));
  use(futureThen(unknown()));
  use(futureValue(unknown()));
  use(futureDelayed(unknown()));
  use(completer(unknown()));
  use(asyncGenerator(unknown()));
  use(awaitFor(unknown()));
  use(breakFromAwaitFor(unknown(), unknown()));
  use(continueInAwaitFor(unknown()));
  use(returnFromAwaitFor(unknown(), unknown()));
  use(returnWithoutValueFromAwaitFor(unknown(), unknown()));
  use(breakFromAwaitForInInnerLoop(unknown(), unknown()));
  use(callAfterBreakFromAwaitFor(unknown(), unknown()));
  use(awaitForOverDoubles(unknown(), unknown()));
  use(awaitForOverLists<String>(unknown(), unknown()));
  use(awaitForWithCapturedEvent(unknown(), unknown()));
  use(awaitForInTryCatch(unknown()));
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
  use(deferredImport());
  use(syncGeneratorChangingCapturedParameter(unknown(), unknown()));
  use(syncGeneratorInClosure(unknown(), unknown()));
  use(asyncGeneratorDelegating(unknown()));
  use(yieldInAwaitFor(unknown(), unknown()));
  use(yieldInTryCatch(unknown()));
  use(yieldInTryFinally(unknown(), unknown()));
}
