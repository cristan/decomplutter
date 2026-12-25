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
int whileLoop(int number) {
  var digits = 1;
  while (number >= 10) {
    number ~/= 10;
    digits++;
  }
  return digits;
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

@entryPoint
void exerciseLoops() {
  use(forLoop(unknown()));
  use(forLoopCountingDown(unknown()));
  use(forInLoop(unknown()));
  use(forLoopOverIndexes(unknown()));
  use(whileLoop(unknown()));
  use(doWhileLoop(unknown()));
  use(breakOutOfLoop(unknown()));
  use(continueInLoop(unknown()));
  use(returnFromLoop(unknown(), unknown()));
  use(breakOutOfNestedLoops(unknown(), unknown()));
  use(elementsChangedInLoop(unknown()));
  use(addInLoopUntilBreak(unknown()));
  use(listChangedDuringForIn(unknown()));
  use(forEachWithClosure(unknown()));
  use(loopOverMap(unknown()));
  use(forLoopFromCallResult());
}
