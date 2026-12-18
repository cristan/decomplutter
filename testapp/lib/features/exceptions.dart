import 'support.dart';

class InsufficientFundsException implements Exception {
  final int shortfall;

  InsufficientFundsException(this.shortfall);

  @override
  String toString() => 'Short by $shortfall';
}

@neverInline
int throwException(int balance, int amount) {
  if (amount > balance) {
    throw InsufficientFundsException(amount - balance);
  }
  return balance - amount;
}

@neverInline
String throwExpression(String message) => message.isEmpty ? throw StateError('No message') : message;

@neverInline
int tryCatch(String text) {
  try {
    return int.parse(text);
  } catch (error) {
    return 0;
  }
}

@neverInline
int catchSpecificType(String text) {
  try {
    return int.parse(text);
  } on FormatException {
    return -1;
  }
}

@neverInline
String catchWithStackTrace(String text) {
  try {
    return int.parse(text).toString();
  } on FormatException catch (error, stackTrace) {
    return '${error.message} $stackTrace';
  }
}

@neverInline
int tryFinally(List<String> log, String text) {
  try {
    return int.parse(text);
  } finally {
    log.add('parsed $text');
  }
}

@neverInline
int rethrowException(List<String> log, String text) {
  try {
    return int.parse(text);
  } catch (error) {
    log.add('failed: $error');
    rethrow;
  }
}

@neverInline
int multipleCatches(List<int> numbers, int index) {
  try {
    return numbers[index] ~/ numbers[0];
  } on RangeError {
    return -1;
  } on UnsupportedError {
    return -2;
  }
}

@entryPoint
void exerciseExceptions() {
  use(throwException(unknown(), unknown()));
  use(throwExpression(unknown()));
  use(tryCatch(unknown()));
  use(catchSpecificType(unknown()));
  use(catchWithStackTrace(unknown()));
  use(tryFinally(unknown(), unknown()));
  use(rethrowException(unknown(), unknown()));
  use(multipleCatches(unknown(), unknown()));
}
