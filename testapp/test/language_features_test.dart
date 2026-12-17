import 'package:flutter_test/flutter_test.dart';
import 'package:testapp/language_features.dart';

void main() {
  test('greets the given name', () {
    expect(greet('World'), 'Hello, World!');
  });

  test('multiplies width by height', () {
    expect(area(3, 4), 12);
  });

  test('converts Celsius to Fahrenheit', () {
    expect(fahrenheit(0), 32);
    expect(fahrenheit(100), 212);
  });

  test('names the sign of a number', () {
    expect(sign(-5), 'negative');
    expect(sign(0), 'zero');
    expect(sign(7), 'positive');
  });

  test('adds all numbers from 1 up to the limit', () {
    expect(sumUpTo(4), 10);
  });

  test('adds all numbers in a list', () {
    expect(sum([1, 2, 3]), 6);
  });

  test('uses the key itself for a setting without a default', () {
    expect(defaultOrKey('theme'), 'dark');
    expect(defaultOrKey('font'), 'font');
  });

  test('describes the default theme', () {
    expect(describeTheme(), 'dark: The default theme is dark');
  });

  test('counts the characters of a text, or zero for null', () {
    expect(lengthOrZero('abc'), 3);
    expect(lengthOrZero(null), 0);
  });

  test('shows the old theme next to the new one', () {
    expect(themeChange(newMap: {'theme': 'light'}), {
      'old': {'theme': 'dark'},
      'new': {'theme': 'light'},
    });
  });

  test('names the configured theme and language', () {
    expect(themeAndLanguage('dark'), 'dark en');
  });

  test('runs as the production flavor once the environment is set', () {
    AppConfig.setEnvironment('dark');
    expect(currentFlavor(), Flavor.production);
  });

  test('signs in before it reads the status', () {
    expect(sessionDetails(), {'status': 'signed in', 'token': 'secret'});
  });

  test('builds the URL for preparing an upload to a device', () {
    expect(prepareUploadUrl('http', '0.0.0.0'), 'http://0.0.0.0:8080/api/localsend/v2/prepare-upload');
  });
}
