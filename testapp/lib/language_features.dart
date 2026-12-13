@pragma('vm:entry-point', 'call')
String greet(String name) => 'Hello, $name!';

@pragma('vm:entry-point', 'call')
int area(int width, int height) => width * height;

@pragma('vm:entry-point', 'call')
double fahrenheit(double celsius) => celsius * 9 / 5 + 32;

@pragma('vm:entry-point', 'call')
String sign(int number) {
  if (number < 0) {
    return 'negative';
  }
  if (number == 0) {
    return 'zero';
  }
  return 'positive';
}

@pragma('vm:entry-point', 'call')
int sumUpTo(int limit) {
  var total = 0;
  for (var number = 1; number <= limit; number++) {
    total += number;
  }
  return total;
}

@pragma('vm:entry-point', 'call')
int sum(List<int> numbers) {
  var total = 0;
  for (final number in numbers) {
    total += number;
  }
  return total;
}

@pragma('vm:entry-point', 'call')
int lengthOrZero(String? text) => text?.length ?? 0;

@pragma('vm:never-inline')
String? valueAt(Map<String, String> values, String key) => values[key];

@pragma('vm:entry-point', 'call')
String valueOrDefault(Map<String, String> values, String key) => valueAt(values, key) ?? 'none';
