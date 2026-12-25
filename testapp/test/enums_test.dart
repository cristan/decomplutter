import 'package:test/test.dart';
import 'package:testapp/features/enums.dart';

void main() {
  test('there are coins of 1 and 10 cents', () {
    expect(Coin.byCents, {1: Coin.penny, 10: Coin.dime});
  });

  test('a penny from 1909 is rare, a dime from that year is not', () {
    expect(enumFieldWithSet(Coin.penny, 1909), true);
    expect(enumFieldWithSet(Coin.dime, 1909), false);
  });

  test('a compass shows the first letter of its direction', () {
    expect(switchOnEnumInLateField(Compass()..direction = Direction.north), 'N');
    expect(switchOnEnumInLateField(Compass()..direction = Direction.west), 'W');
  });

  test('shows the label of the tonal spot scheme', () {
    expect(fieldOfEnumWithUnusedValue(SchemeVariant.tonalSpot), 'Scheme: tonal spot');
  });

  test('a purchase gives an empty map', () {
    expect(mapWithUnusedEnumAsKey(PurchaseItem.donate5), {});
  });
}
