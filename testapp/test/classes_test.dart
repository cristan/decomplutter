import 'package:test/test.dart';
import 'package:testapp/features/classes.dart';

void main() {
  test('describes a dog as an animal and a good dog', () {
    expect(superCall('Aves'), 'An animal called Aves, a good dog');
  });

  test('reading the token signs in, even when nothing uses it', () {
    expect(lateFieldWithUnusedValue(), 'signed in');
  });

  test('an upload can get its folder after it is created', () {
    expect(lateFieldLeftUnsetByConstructor('Download', 'photo.jpg'), 'Download/photo.jpg');
  });
}
