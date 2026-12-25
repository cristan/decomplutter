import 'package:test/test.dart';
import 'package:testapp/features/math.dart';

void main() {
  test('tells whether a number is less than another', () {
    expect(intLessThan(443, 53317), true);
    expect(intLessThan(53317, 443), false);
    expect(intLessThan(443, 443), false);
  });

  test('tells whether a text is a number', () {
    expect(tryParseInt('53317') == null, false);
    expect(tryParseInt('LocalSend') == null, true);
  });
}
