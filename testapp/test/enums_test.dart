import 'package:test/test.dart';
import 'package:testapp/features/enums.dart';

void main() {
  test('shows the label of the tonal spot scheme', () {
    expect(fieldOfEnumWithUnusedValue(SchemeVariant.tonalSpot), 'Scheme: tonal spot');
  });

  test('a purchase gives an empty map', () {
    expect(mapWithUnusedEnumAsKey(PurchaseItem.donate5), {});
  });
}
