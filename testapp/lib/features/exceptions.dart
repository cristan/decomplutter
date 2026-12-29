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
int throwRangeError(String text, int? start) {
  if (start == null) {
    return text.length;
  }
  if (start < 0 || start > text.length) {
    throw RangeError.range(start, 0, text.length);
  }
  return text.length - start;
}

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
int catchSeveralTypes(String text) {
  try {
    if (text.isEmpty) throw StateError('No text');
    return int.parse(text);
  } on FormatException {
    return -1;
  } on StateError {
    return -2;
  }
}

@neverInline
String catchNullCheck(String? text) {
  try {
    return text!;
  } catch (error) {
    return 'none';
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
bool hasStackFrames(Object stackTrace) => Error.safeToString(stackTrace).isNotEmpty;

@neverInline
bool passCaughtStackTraceOn(String text) {
  try {
    return int.parse(text) < 0;
  } catch (error, stackTrace) {
    return hasStackFrames(stackTrace) && Error.safeToString(error).isNotEmpty;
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
String returnInTryCatchFinally(List<String> log, String text) {
  try {
    if (int.parse(text) < 0) {
      return 'negative';
    }
    return 'positive';
  } catch (error) {
    log.add('failed: $error');
    return 'invalid';
  } finally {
    log.add(text);
  }
}

@neverInline
int lengthAfterFinally(List<String> log, String text) {
  try {
    return int.parse(text);
  } catch (error) {
    log.add('failed');
  } finally {
    log.add(text);
  }
  return log.length;
}

@neverInline
int finallyWithVariable(List<String> log, String text) {
  try {
    return int.parse(text);
  } finally {
    final trimmed = text.trim();
    log.add(trimmed);
    log.add(trimmed);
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
int throwWithStackTrace(String text) {
  try {
    return int.parse(text);
  } catch (error, stackTrace) {
    Error.throwWithStackTrace(StateError('No number: $text'), stackTrace);
  }
}

@neverInline
String tryBeforeLoop(String text, String length) {
  final int wantedLength;
  try {
    wantedLength = int.parse(length);
  } catch (error) {
    return text;
  }
  var padded = text;
  while (padded.length < wantedLength) {
    padded = '0$padded';
  }
  return padded;
}

@neverInline
int logAfterTry(List<String> log, String text) {
  final int number;
  try {
    if (text.isEmpty) throw StateError('No text');
    number = int.parse(text);
  } catch (error) {
    return -1;
  }
  log.add(text);
  return number;
}

@neverInline
int tryInLoop(String text) {
  var radix = 10;
  while (true) {
    try {
      return int.parse(text, radix: radix);
    } catch (error) {
      if (radix == 16) rethrow;
      radix += 6;
    }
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

@neverInline
Future<bool> catchWhereNothingThrows() async {
  try {
    return false;
  } catch (error) {
    return false;
  }
}

@entryPoint
void exerciseExceptions() {
  use(throwException(unknown(), unknown()));
  use(throwExpression(unknown()));
  use(throwRangeError(unknown(), unknown()));
  use(tryCatch(unknown()));
  use(catchSpecificType(unknown()));
  use(catchSeveralTypes(unknown()));
  use(catchNullCheck(unknown()));
  use(catchWithStackTrace(unknown()));
  use(passCaughtStackTraceOn(unknown()));
  use(tryFinally(unknown(), unknown()));
  use(finallyWithVariable(unknown(), unknown()));
  use(rethrowException(unknown(), unknown()));
  use(lengthAfterFinally(unknown(), unknown()));
  use(returnInTryCatchFinally(unknown(), unknown()));
  use(throwWithStackTrace(unknown()));
  use(tryBeforeLoop(unknown(), unknown()));
  use(tryInLoop(unknown()));
  use(logAfterTry(unknown(), unknown()));
  use(multipleCatches(unknown(), unknown()));
  use(catchWhereNothingThrows());
}
