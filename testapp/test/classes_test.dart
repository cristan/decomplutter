import 'package:test/test.dart';
import 'package:testapp/features/classes.dart';

void main() {
  test('describes a dog as an animal and a good dog', () {
    expect(superCall('Aves'), 'An animal called Aves, a good dog');
  });
}
