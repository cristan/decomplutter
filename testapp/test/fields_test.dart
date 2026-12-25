import 'package:test/test.dart';
import 'package:testapp/features/fields.dart';
import 'package:testapp/features/type_system.dart';

void main() {
  test('halves the side of a square, or gives 1 when the half is zero or less', () {
    expect(doubleReturnedAfterObjectRead(Box(Square(0.5))), 0.25);
    expect(doubleReturnedAfterObjectRead(Box(Square(-0.5))), 1.0);
    expect(doubleReturnedAfterObjectRead(Box(Square(-0.0))), 1.0);
    expect(doubleReturnedAfterObjectRead(Box(Square(double.nan))).isNaN, true);
  });

  test('keeps the number of attempts and the delay it is created with', () {
    expect(intsPassedToConstructor(), [3, 250]);
  });
}
