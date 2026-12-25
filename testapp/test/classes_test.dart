import 'package:test/test.dart';
import 'package:testapp/features/classes.dart';
import 'package:testapp/features/objects.dart';

import 'hidden_from_compiler.dart';

void main() {
  test('describes a dog as an animal and a good dog', () {
    expect(superCall('Aves'), 'An animal called Aves, a good dog');
  });

  test('gives half of a whole number, with its decimals', () {
    expect([smallIntToDouble(Dog('Aves', goodBoy: true)), smallIntToDouble(Dog('Aves', goodBoy: false))], [4.5, 2.5]);
  });

  test('tells two points at the same place from two at different places', () {
    expect(hashCodesOfTwoObjects(Point(443, 53317), Point(443, 53317)), true);
    expect(hashCodesOfTwoObjects(Point(443, 53317), Point(53317, 443)), false);
  });

  test('reading the token signs in, even when nothing uses it', () {
    expect(lateFieldWithUnusedValue(), 'signed in');
  });

  test('gives addresses with the same IP the same number only when their ports match', () {
    expect(objectHashCode(HttpAddress('0.0.0.0', 53317)) == objectHashCode(HttpsAddress('0.0.0.0', 53317)), true);
    expect(objectHashCode(HttpAddress('0.0.0.0', 53317)) == objectHashCode(HttpAddress('0.0.0.0', 443)), false);
  });

  test('gives an HTTP status its code as its number', () {
    expect(objectHashCode(HttpStatus(403)), 403);
  });

  test('gives the old name of a theme only when the theme gets another name', () {
    final dark = ThemeDescription()..name = 'dark';
    expect([replacedName(dark, hiddenFromCompiler(true)), dark.name], ['dark', 'light']);
    final blue = ThemeDescription()..name = 'blue';
    expect([replacedName(blue, hiddenFromCompiler(false)), blue.name], [null, 'blue']);
  });

  test('says none for a theme that keeps its name', () {
    expect(replacedNameOrNone(ThemeDescription()..name = 'dark', hiddenFromCompiler(true)), 'dark');
    expect(replacedNameOrNone(ThemeDescription()..name = 'dark', hiddenFromCompiler(false)), 'none');
  });

  test('an upload can get its folder after it is created', () {
    expect(lateFieldLeftUnsetByConstructor('Download', 'photo.jpg'), 'Download/photo.jpg');
  });

  test('uses the folder of the upload when no other folder is given', () {
    final upload = Upload('photo.jpg')..saveIn('Download');
    expect(lateFieldAsFallback(hiddenFromCompiler('Pictures'), upload), 'Pictures');
    expect(lateFieldAsFallback(null, upload), 'Download');
  });

  test('shows the tray icon and opens the window', () {
    final trayIcon = TrayIcon();
    final window = AppWindow();
    callsOfMethodsWithEqualCode(Desktop()
      ..trayIcon = trayIcon
      ..window = window);
    expect([trayIcon.isShown, window.isOpen], [true, true]);
  });

  test('gives back the temperature in Fahrenheit that it was set to', () {
    expect(instanceSetter(212.0), 212.0);
  });

  test('a new temperature is 0.0 degrees Celsius', () {
    expect(createWithZeroDouble(), 'Celsius: 0.0');
  });

  test('a car with seven seats has four wheels', () {
    final car = subclassOfClassWithFactory(7);
    expect([car.seats, car.wheels], [7, 4]);
  });

  test('a theme without a sentence gets its name instead', () {
    final light = objectWithDefaultInField('light', null);
    expect([light.name, light.sentence], ['light', 'light']);
    expect(objectWithDefaultInField('light', 'The theme is light').sentence, 'The theme is light');
  });
}
