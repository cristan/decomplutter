@pragma('vm:never-inline')
String staticUnused(String first, String second, String unused) => '$first-$second';

@pragma('vm:never-inline')
String namedUnused({required String first, required String second, required String unused}) => '$first-$second';

@pragma('vm:never-inline')
String tornOffUnused(String first, String second, String unused) => '$first-$second';

abstract class Describer {
  String describe(String first, String second, String third);
}

class UsesAll implements Describer {
  @override
  @pragma('vm:never-inline')
  String describe(String first, String second, String third) => '$first-$second-$third';
}

class UsesTwo implements Describer {
  @override
  @pragma('vm:never-inline')
  String describe(String first, String second, String third) => '$first+$second';
}

String exerciseUnusedParameters(String seed) {
  final first = '$seed.1';
  final second = '$seed.2';
  final third = '$seed.3';
  final Function tornOff = tornOffUnused;
  final describers = <Describer>[UsesAll(), UsesTwo()];
  final described = describers[seed.length % 2].describe(first, second, third);
  return [
    staticUnused(first, second, third),
    namedUnused(first: first, second: second, unused: third),
    tornOff(first, second, third) as String,
    described,
  ].join(',');
}
