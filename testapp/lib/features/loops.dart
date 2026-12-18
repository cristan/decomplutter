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
  use(forEachWithClosure(unknown()));
  use(loopOverMap(unknown()));
}
