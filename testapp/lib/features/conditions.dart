import 'support.dart';

@neverInline
bool logicalAnd(bool a, bool b) => a && b;

@neverInline
bool logicalOr(bool a, bool b) => a || b;

@neverInline
bool logicalNot(bool a) => !a;

@neverInline
bool isInRange(int value, int min, int max) => value >= min && value <= max;

// The compiler writes 512000 as a number shifted left.
@neverInline
bool isLargeFile(int bytes) => bytes >= 512000;

@neverInline
int conditionalExpression(bool condition, int a, int b) => condition ? a : b;

@neverInline
String ifElse(int number) {
  if (number < 0) {
    return 'negative';
  } else {
    return 'not negative';
  }
}

@neverInline
String ifElseChain(int number) {
  if (number < 0) {
    return 'negative';
  }
  if (number == 0) {
    return 'zero';
  }
  return 'positive';
}

@neverInline
int ifWithoutElse(int number) {
  var result = number;
  if (number < 0) {
    result = -number;
  }
  return result;
}

@neverInline
String ifFlagIsSet(int flags) {
  if (flags & 16 != 0) {
    return 'set';
  }
  return 'not set';
}

@neverInline
int fileModeWithoutGroupWrite(String octalFileMode) {
  final fileMode = int.parse(octalFileMode, radix: 8);
  return fileMode & 16 != 0 ? fileMode - 16 : fileMode;
}

@neverInline
String ifIndexIsFound(int index) {
  if (index == -1) {
    return 'not found';
  }
  return 'found';
}

@neverInline
String ifBelowNegativeNumber(int latitude) {
  if (latitude < -90) {
    return 'outside the map';
  }
  return 'on the map';
}

@neverInline
List<int> choiceBetweenNumbers(bool isLarge) => [isLarge ? 21 : 13];

@neverInline
String nestedIf(int a, int b) {
  if (a > 0) {
    if (b > 0) {
      return 'both positive';
    }
    return 'only a positive';
  }
  return 'a not positive';
}

@neverInline
bool addName(List<String> names, String name) {
  names.add(name);
  return names.length > 1;
}

@neverInline
String ifWithCallsAndLogicalOperators(List<String> names, bool isFirst, bool isLast) {
  if (isFirst && addName(names, 'first') || isLast && addName(names, 'last')) {
    names.add('more than one');
  }
  return names.join(', ');
}

@neverInline
String switchOnInt(int day) {
  switch (day) {
    case 1:
      return 'Monday';
    case 2:
      return 'Tuesday';
    case 6:
    case 7:
      return 'Weekend';
    default:
      return 'Midweek';
  }
}

@neverInline
int switchOnString(String unit) {
  switch (unit) {
    case 'KB':
      return 1000;
    case 'MB':
      return 1000000;
    default:
      return 1;
  }
}

@neverInline
String switchExpression(int statusCode) => switch (statusCode) {
  200 => 'OK',
  404 => 'Not Found',
  500 => 'Internal Server Error',
  _ => 'Unknown',
};

@neverInline
String switchExpressionWithRanges(int number) => switch (number) {
  < 0 => 'negative',
  0 => 'zero',
  >= 1 && <= 9 => 'digit',
  _ => 'large',
};

@neverInline
String switchOnNegativeInts(int errorCode) => switch (errorCode) {
  -1 => 'unknown',
  -2 => 'hostLookup',
  -3 => 'unsupportedAuthScheme',
  -4 => 'authentication',
  -5 => 'proxyAuthentication',
  -6 => 'connect',
  -7 => 'io',
  -8 => 'timeout',
  -9 => 'redirectLoop',
  -10 => 'unsupportedScheme',
  -11 => 'failedSslHandshake',
  -12 => 'badUrl',
  -13 => 'file',
  -14 => 'fileNotFound',
  -15 => 'tooManyRequests',
  -16 => 'unsafeResource',
  _ => throw ArgumentError('Could not find a WebResourceErrorType for error code: $errorCode'),
};

@neverInline
String switchInsideRangeCheck(int version) {
  if (version >= 3) {
    switch (version) {
      case 1:
      case 8:
      case 17:
        return 'entry, metadata';
      case 2:
      case 5:
        return 'metadata';
      case 3:
      case 7:
      case 12:
        return 'covers';
      case 4:
        return 'videoPlayback';
      case 6:
        return 'all';
      case 9:
      case 14:
        return 'none';
      case 10:
        return 'entry, vaults';
      case 11:
        return 'dynamicAlbums';
      case 13:
        return 'entry';
      case 15:
        return 'debug';
      case 16:
        return 'dateTaken, metadata';
    }
  }
  return 'none';
}

@neverInline
String switchWithGuard(int a, int b) {
  switch (a) {
    case 0 when b == 0:
      return 'both zero';
    case 0:
      return 'a zero';
    default:
      return 'a not zero';
  }
}

@neverInline
String conditionalExpressionWithCall(List<String> names, bool isNew) {
  final hasMore = isNew ? addName(names, 'Documents') : names.isEmpty;
  return '$hasMore: ${names.join(', ')}';
}

@neverInline
Object? conditionalExpressionTestedAsBool(bool isSet, Object? setting) {
  final value = isSet ? setting : false;
  if (value is bool && value) {
    use('enabled');
  }
  return value;
}

@entryPoint
void exerciseConditions() {
  use(logicalAnd(unknown(), unknown()));
  use(logicalOr(unknown(), unknown()));
  use(logicalNot(unknown()));
  use(isInRange(unknown(), unknown(), unknown()));
  use(conditionalExpression(unknown(), unknown(), unknown()));
  use(isLargeFile(unknown()));
  use(ifElse(unknown()));
  use(ifElseChain(unknown()));
  use(ifWithoutElse(unknown()));
  use(ifFlagIsSet(unknown()));
  use(fileModeWithoutGroupWrite(unknown()));
  use(ifIndexIsFound(unknown()));
  use(ifBelowNegativeNumber(unknown()));
  use(choiceBetweenNumbers(unknown()));
  use(nestedIf(unknown(), unknown()));
  use(ifWithCallsAndLogicalOperators(unknown(), unknown(), unknown()));
  use(switchOnInt(unknown()));
  use(switchOnString(unknown()));
  use(switchExpression(unknown()));
  use(switchOnNegativeInts(unknown()));
  use(switchInsideRangeCheck(unknown()));
  use(switchExpressionWithRanges(unknown()));
  use(switchWithGuard(unknown(), unknown()));
  use(conditionalExpressionWithCall(unknown(), unknown()));
  use(conditionalExpressionTestedAsBool(unknown(), unknown()));
}
