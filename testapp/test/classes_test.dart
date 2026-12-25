import 'package:test/test.dart';
import 'package:testapp/features/classes.dart';

void main() {
  test('describes a dog as an animal and a good dog', () {
    expect(superCall('Aves'), 'An animal called Aves, a good dog');
  });

  test('tells two points at the same place from two at different places', () {
    expect(hashCodesOfTwoObjects(Point(443, 53317), Point(443, 53317)), true);
    expect(hashCodesOfTwoObjects(Point(443, 53317), Point(53317, 443)), false);
  });

  test('reading the token signs in, even when nothing uses it', () {
    expect(lateFieldWithUnusedValue(), 'signed in');
  });

  test('an upload can get its folder after it is created', () {
    expect(lateFieldLeftUnsetByConstructor('Download', 'photo.jpg'), 'Download/photo.jpg');
  });

  test('gives back the temperature in Fahrenheit that it was set to', () {
    expect(instanceSetter(212.0), 212.0);
  });

  test('a new temperature is 0.0 degrees Celsius', () {
    expect(createWithZeroDouble(), 'Celsius: 0.0');
  });
}
