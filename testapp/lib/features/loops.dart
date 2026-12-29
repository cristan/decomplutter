import 'support.dart';

@neverInline
int forLoop(int limit) {
  var total = 0;
  for (var number = 1; number <= limit; number++) {
    total += number;
  }
  return total;
}

@neverInline
int forLoopCountingDown(int start) {
  var steps = 0;
  for (var number = start; number > 0; number -= 2) {
    steps++;
  }
  return steps;
}

@neverInline
int forInLoop(List<int> numbers) {
  var total = 0;
  for (final number in numbers) {
    total += number;
  }
  return total;
}

@neverInline
int forLoopOverIndexes(List<int> numbers) {
  var total = 0;
  for (var index = 0; index < numbers.length; index++) {
    total += numbers[index] * index;
  }
  return total;
}

@neverInline
double forLoopAddingDoubles(double first, double second, double third) {
  final opacities = [first, second, third];
  var total = 0.0;
  for (var index = 0; index < opacities.length; index++) {
    total += opacities[index];
  }
  return total;
}

@neverInline
int whileLoop(int number) {
  var digits = 1;
  while (number >= 10) {
    number ~/= 10;
    digits++;
  }
  return digits;
}

@neverInline
bool whileLoopAfterWhileLoop(int longitude) {
  while (longitude < -180) {
    longitude += 360;
  }
  while (longitude > 180) {
    longitude -= 360;
  }
  return longitude < 0;
}

@neverInline
int doWhileLoop(int number) {
  var steps = 0;
  do {
    number ~/= 2;
    steps++;
  } while (number > 0);
  return steps;
}

@neverInline
int breakOutOfLoop(List<int> numbers) {
  var index = 0;
  for (final number in numbers) {
    if (number < 0) {
      break;
    }
    index++;
  }
  return index;
}

@neverInline
int continueInLoop(List<int> numbers) {
  var total = 0;
  for (final number in numbers) {
    if (number.isOdd) {
      continue;
    }
    total += number;
  }
  return total;
}

@neverInline
int returnFromLoop(List<String> names, String wanted) {
  for (var index = 0; index < names.length; index++) {
    if (names[index] == wanted) {
      return index;
    }
  }
  return -1;
}

@neverInline
String breakOutOfNestedLoops(List<List<int>> rows, int wanted) {
  var found = 'none';
  outer:
  for (var row = 0; row < rows.length; row++) {
    for (var column = 0; column < rows[row].length; column++) {
      if (rows[row][column] == wanted) {
        found = '$row,$column';
        break outer;
      }
    }
  }
  return found;
}

@neverInline
List<int> elementsChangedInLoop(List<int> numbers) {
  final totals = numbers.toList();
  for (var index = 1; index < totals.length; index++) {
    totals[index] += totals[index - 1];
  }
  return totals;
}

@neverInline
List<String> addInLoopUntilBreak(List<int> numbers) {
  final positive = <String>[];
  for (final number in numbers.toList()) {
    if (number < 0) {
      break;
    }
    positive.add('$number');
  }
  return positive;
}

@neverInline
List<int> addInSomeIterations(int number) {
  final divisors = <int>[];
  for (var divisor = 1; divisor <= number; divisor++) {
    if (number % divisor == 0) {
      divisors.add(divisor);
    }
  }
  return divisors;
}

@neverInline
List<List<int>> newListInLoop(int count) {
  final rows = <List<int>>[];
  for (var length = 1; length <= count; length++) {
    final row = <int>[];
    for (var number = 1; number <= length; number++) {
      row.add(number);
    }
    rows.add(row);
  }
  return rows;
}

@neverInline
List<int> listChangedDuringForIn(List<int> numbers) {
  final remaining = [...numbers];
  for (final number in remaining) {
    if (number < 0) {
      remaining.remove(number);
    }
  }
  return remaining;
}

@neverInline
int forEachWithClosure(List<int> numbers) {
  var total = 0;
  numbers.forEach((number) {
    total += number;
  });
  return total;
}

@neverInline
int loopOverMap(Map<String, int> counts) {
  var total = 0;
  for (final entry in counts.entries) {
    total += entry.key.length * entry.value;
  }
  return total;
}

@neverInline
List<String> forLoopFromCallResult() {
  final steps = <String>[];
  final total = unknown<int>();
  for (var left = total; left > 0; left--) {
    steps.add('$left of $total');
  }
  return steps;
}

@neverInline
String switchInLoop(int oldVersion, int newVersion) {
  var changedTables = '';
  for (var version = oldVersion; version < newVersion; version++) {
    final String tables;
    switch (version) {
      case 1:
      case 8:
      case 17:
        tables = 'entry, metadata';
      case 2:
      case 5:
        tables = 'metadata';
      case 3:
      case 7:
      case 12:
        tables = 'covers';
      case 4:
        tables = 'videoPlayback';
      case 6:
        return 'all';
      case 9:
      case 14:
        continue;
      case 10:
        tables = 'entry, vaults';
      case 11:
        tables = 'dynamicAlbums';
      case 13:
        tables = 'entry';
      case 15:
        tables = 'debug';
      case 16:
        tables = 'dateTaken, metadata';
      default:
        return changedTables;
    }
    changedTables += '$version: $tables\n';
  }
  return changedTables;
}

@neverInline
String switchThatEndsLoop(int number) {
  var rest = number;
  while (true) {
    switch (rest) {
      case 0:
        return '0';
      case 1:
        return '1';
      case 2:
        return '2';
      case 3:
        return '3';
      case 4:
        return '4';
      case 5:
        return '5';
      case 6:
        return '6';
      case 7:
        return '7';
      case 8:
        return '8';
      case 9:
        return '9';
      case 10:
        return 'A';
      case 11:
        return 'B';
      case 12:
        return 'C';
      case 13:
        return 'D';
      case 14:
        return 'E';
      case 15:
        return 'F';
    }
    rest >>>= 4;
  }
}

@entryPoint
void exerciseLoops() {
  use(forLoop(unknown()));
  use(forLoopCountingDown(unknown()));
  use(forInLoop(unknown()));
  use(forLoopOverIndexes(unknown()));
  use(forLoopAddingDoubles(unknown(), unknown(), unknown()));
  use(whileLoop(unknown()));
  use(whileLoopAfterWhileLoop(unknown()));
  use(doWhileLoop(unknown()));
  use(breakOutOfLoop(unknown()));
  use(continueInLoop(unknown()));
  use(returnFromLoop(unknown(), unknown()));
  use(breakOutOfNestedLoops(unknown(), unknown()));
  use(elementsChangedInLoop(unknown()));
  use(addInLoopUntilBreak(unknown()));
  use(addInSomeIterations(unknown()));
  use(newListInLoop(unknown()));
  use(listChangedDuringForIn(unknown()));
  use(forEachWithClosure(unknown()));
  use(loopOverMap(unknown()));
  use(forLoopFromCallResult());
  use(switchInLoop(unknown(), unknown()));
  use(switchThatEndsLoop(unknown()));
}
