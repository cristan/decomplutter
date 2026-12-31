import 'package:test/test.dart';
import 'package:testapp/features/enums.dart';

import 'never_constant.dart';

void main() {
  test('reads an enum name from a constant list', () {
    expect([enumNameFromConstantList(0), enumNameFromConstantList(1)], ['development', 'production']);
  });

  test('there are coins of 1 and 10 cents', () {
    expect(Coin.byCents, {1: Coin.penny, 10: Coin.dime});
  });

  test('a penny from 1909 is rare, a dime from that year is not', () {
    expect(enumFieldWithSet(Coin.penny, 1909), true);
    expect(enumFieldWithSet(Coin.dime, 1909), false);
  });

  test('the picture of a coin is named after it', () {
    expect(Coin.penny.picture, 'assets/penny.png');
    expect(Coin.dime.picture, 'assets/dime.png');
  });

  test('a compass shows the first letter of its direction', () {
    expect(switchOnEnumInLateField(Compass()..direction = Direction.north), 'N');
    expect(switchOnEnumInLateField(Compass()..direction = Direction.west), 'W');
  });

  test('shows the name and index of a new direction', () {
    final compass = Compass()..direction = Direction.north;
    expect(compass.fieldOfEnumInLateField(Direction.west), 'W3');
  });

  test('shows the number of the current flavor', () {
    isRelease = true;
    expect(fieldOfReturnedEnum(), 'Flavor 1');
  });

  test('shows the label of the tonal spot scheme', () {
    expect(fieldOfEnumWithUnusedValue(SchemeVariant.tonalSpot), 'Scheme: tonal spot');
  });

  test('the name of a direction is its first letter', () {
    expect(Direction.south.name, 'S');
  });

  test('shows the name of a locale in its own language', () {
    expect(AppLocale.en.localName, 'English');
    expect(AppLocale.cs.localName, 'Česky');
    expect(AppLocale.fr.localName, 'Français');
  });

  test('describes the locale that was shown before the new one', () {
    expect(switchOnEnumFromChangedField(AppLocale.ar), '0: ltr');
    expect(switchOnEnumFromChangedField(AppLocale.en), '1: rtl');
  });

  test('a purchase gives an empty map', () {
    expect(mapWithUnusedEnumAsKey(PurchaseItem.donate5), {});
  });

  test('comparison with an enum value', () {
    expect(enumComparison(Flavor.production), true);
    expect(enumComparison(Flavor.development), false);
  });

  test('writes the name of a field read from one of two enum values', () {
    expect(fieldOfEitherEnumValue(neverConstant(true)), 'production');
    expect(fieldOfEitherEnumValue(neverConstant(false)), 'development');
  });

  test('getter of an extension of the SDK', () {
    expect(enumFromString(neverConstant('production')), Flavor.production);
    expect(enumFromString(neverConstant('staging')), null);
  });

  test('method of an enum', () {
    expect(enhancedEnumMethod(Direction.north), Direction.south);
  });

  test('two enums with the same name', () {
    expect(flavorToDto(neverConstant(Flavor.production)).index, 1);
    expect(flavorToDto(neverConstant(Flavor.development)).index, 0);
    expect(flavorToDto(neverConstant(Flavor.production)) == neverConstant<Object>(Flavor.production), false);
  });

  test('getter of an enum', () {
    expect(enhancedEnumGetter(Coin.dime), 0.1);
  });
}
