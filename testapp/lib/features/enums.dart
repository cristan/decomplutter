import 'support.dart';

enum Flavor { development, production }

@neverInline
Flavor enumValue() => Flavor.production;

@neverInline
bool enumComparison(Flavor flavor) => flavor == Flavor.production;

@neverInline
String switchOnEnum(Flavor flavor) {
  switch (flavor) {
    case Flavor.development:
      return 'dev';
    case Flavor.production:
      return 'prod';
  }
}

@neverInline
String switchExpressionOnEnum(Flavor flavor) => switch (flavor) {
  Flavor.development => 'dev',
  Flavor.production => 'prod',
};

@neverInline
String enumName(Flavor flavor) => flavor.name;

/// Exercises the public enum `name` getter from a non-enum receiver owner.
/// This guards the emitter against using only the enclosing function class to
/// decide whether the AOT `_name` access is the public getter.
class EnumNameConsumer {
  @neverInline
  String render(Flavor flavor) => 'Flavor.${flavor.name}';
}

/// A same-library private member named `_name` must remain private. It is not
/// the SDK enum backing access and must not be rewritten to `.name`.
class PrivateNameHolder {
  final String _name;

  const PrivateNameHolder(this._name);

  @neverInline
  String read() => _name;
}

/// A private method with the same spelling is a negative control for the
/// Enum.name lowering rule.
class PrivateNameMethodHolder {
  @neverInline
  String _name() => 'private-method';

  @neverInline
  String read() => _name();
}

@neverInline
String enumNameFromNonEnumOwner(Flavor flavor) => EnumNameConsumer().render(flavor);

@neverInline
String privateNameFromNonEnumOwner() => const PrivateNameHolder('private').read();

@neverInline
String privateNameMethodFromNonEnumOwner() => PrivateNameMethodHolder().read();

@neverInline
int enumIndex(Flavor flavor) => flavor.index;

@neverInline
List<Flavor> enumValues() => Flavor.values;

@neverInline
Flavor enumByName(String name) => Flavor.values.byName(name);

@neverInline
Flavor? enumFromString(String name) => Flavor.values.where((flavor) => flavor.name == name).firstOrNull;

@neverInline
Flavor flavorOf(bool isRelease) => isRelease ? Flavor.production : Flavor.development;

bool isRelease = false;

@neverInline
Flavor currentFlavor() => flavorOf(isRelease);

@neverInline
String fieldOfReturnedEnum() => 'Flavor ${currentFlavor().index}';

@neverInline
String fieldOfEitherEnumValue(bool isRelease) => (isRelease ? Flavor.production : Flavor.development).name;

enum Coin {
  penny(1, {1909, 1914}),
  dime(10, {1894, 1916});

  final int cents;
  final Set<int> rareYears;

  const Coin(this.cents, this.rareYears);

  static final Map<int, Coin> _coinOfCents = {penny.cents: penny, dime.cents: dime};

  static Map<int, Coin> get byCents => _coinOfCents;

  @neverInline
  double get euros => cents / 100;

  @neverInline
  String get picture => 'assets/$name.png';
}

@neverInline
double enhancedEnumGetter(Coin coin) => coin.euros;

@neverInline
int enhancedEnumField(Coin coin) => coin.cents;

@neverInline
bool enumFieldWithSet(Coin coin, int year) => coin.rareYears.contains(year);

enum Direction implements Comparable<Direction> {
  north,
  east,
  south,
  west;

  @neverInline
  String get name => const ['N', 'E', 'S', 'W'][index];

  @neverInline
  Direction get opposite => Direction.values[(index + 2) % 4];

  @override
  @neverInline
  int compareTo(Direction other) => index - other.index;
}

@neverInline
Direction enhancedEnumMethod(Direction direction) => direction.opposite;

class Compass {
  late Direction direction;

  @neverInline
  String fieldOfEnumInLateField(Direction newDirection) {
    direction = newDirection;
    return '${newDirection.name}${direction.index}';
  }
}

@neverInline
String switchOnEnumInLateField(Compass compass) {
  switch (compass.direction) {
    case Direction.north:
      return 'N';
    case Direction.east:
      return 'E';
    case Direction.south:
      return 'S';
    case Direction.west:
      return 'W';
  }
}

@neverInline
int enumCompareTo(Direction a, Direction b) => a.compareTo(b);

enum AppLocale {
  en,
  ar,
  az,
  be,
  bg,
  bn,
  ca,
  cs,
  da,
  de,
  el,
  et,
  eu,
  fa,
  fi,
  fr;

  @neverInline
  String get localName => switch (this) {
    AppLocale.en => 'English',
    AppLocale.ar => 'العربية',
    AppLocale.az => 'Azərbaycanca',
    AppLocale.be => 'Беларуская',
    AppLocale.bg => 'Български',
    AppLocale.bn => 'বাংলা',
    AppLocale.ca => 'Català',
    AppLocale.cs => 'Česky',
    AppLocale.da => 'Dansk',
    AppLocale.de => 'Deutsch',
    AppLocale.el => 'Ελληνικά',
    AppLocale.et => 'Eesti keel',
    AppLocale.eu => 'Euskara',
    AppLocale.fa => 'فارسی',
    AppLocale.fi => 'Suomi',
    AppLocale.fr => 'Français',
  };
}

AppLocale shownLocale = AppLocale.en;

@neverInline
String switchOnEnumFromChangedField(AppLocale newLocale) {
  final locale = shownLocale;
  final index = locale.index;
  shownLocale = newLocale;
  switch (locale) {
    case AppLocale.ar:
    case AppLocale.fa:
      return '$index: rtl';
    case AppLocale.en:
    case AppLocale.az:
    case AppLocale.be:
    case AppLocale.bg:
    case AppLocale.bn:
    case AppLocale.ca:
    case AppLocale.cs:
    case AppLocale.da:
    case AppLocale.de:
    case AppLocale.el:
    case AppLocale.et:
    case AppLocale.eu:
    case AppLocale.fi:
    case AppLocale.fr:
      return '$index: ltr';
  }
}

/// No code uses `neutral`, so the compiler drops it.
enum SchemeVariant {
  monochrome('monochrome'),
  neutral('neutral'),
  tonalSpot('tonal spot');

  final String label;

  const SchemeVariant(this.label);
}

@neverInline
String fieldOfEnumWithUnusedValue(SchemeVariant variant) => 'Scheme: ${variant.label}';

/// The only function that gets one of its values ignores it, so the compiler drops all of them.
enum PurchaseItem { donate5, donate10 }

@neverInline
Map<PurchaseItem, String> mapWithUnusedEnumAsKey(PurchaseItem ignored) => {};

/// Creates the values that the features above receive, as the compiler would otherwise conclude that they can't exist.
@entryPoint
List<Object> createEnumArguments() => [Coin.penny, Coin.dime, Direction.north, ...AppLocale.values];

@entryPoint
void exerciseEnums() {
  use(enumValue());
  use(enumComparison(unknown()));
  use(switchOnEnum(unknown()));
  use(switchExpressionOnEnum(unknown()));
  use(enumName(unknown()));
  use(enumNameFromNonEnumOwner(unknown()));
  use(privateNameFromNonEnumOwner());
  use(privateNameMethodFromNonEnumOwner());
  use(enumIndex(unknown()));
  use(enumValues());
  use(enumByName(unknown()));
  use(enumFromString(unknown()));
  // The app keeps the function's return type because a closure is made of it.
  use(currentFlavor);
  isRelease = unknown();
  use(fieldOfReturnedEnum());
  use(fieldOfEitherEnumValue(unknown()));
  use(enhancedEnumGetter(unknown()));
  use(enhancedEnumField(unknown()));
  use(unknown<Coin>().picture);
  use(enumFieldWithSet(unknown(), unknown()));
  use(enhancedEnumMethod(unknown()));
  use(unknown<Direction>().name);
  use(switchOnEnumInLateField(Compass()..direction = unknown()));
  use(Compass().fieldOfEnumInLateField(unknown()));
  use(enumCompareTo(unknown(), unknown()));
  use(Coin.byCents);
  use(unknown<AppLocale>().localName);
  use(switchOnEnumFromChangedField(unknown()));
  use(fieldOfEnumWithUnusedValue(SchemeVariant.monochrome));
  use(fieldOfEnumWithUnusedValue(SchemeVariant.tonalSpot));
  use(mapWithUnusedEnumAsKey(PurchaseItem.donate5));
}
