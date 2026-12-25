import 'package:test/test.dart';
import 'package:testapp/features/enums.dart';

void main() {
  test('a penny from 1909 is rare, a dime from that year is not', () {
    expect(enumFieldWithSet(Coin.penny, 1909), true);
    expect(enumFieldWithSet(Coin.dime, 1909), false);
  });

  test('shows the label of the tonal spot scheme', () {
    expect(fieldOfEnumWithUnusedValue(SchemeVariant.tonalSpot), 'Scheme: tonal spot');
  });

  test('a purchase gives an empty map', () {
    expect(mapWithUnusedEnumAsKey(PurchaseItem.donate5), {});
  });
}
