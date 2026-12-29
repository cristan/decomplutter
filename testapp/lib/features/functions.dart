import 'classes.dart';
import 'enums.dart';
import 'objects.dart';
import 'support.dart';

@neverInline
int square(int value) => value * value;

@neverInline
int callFunction(int value) => square(value) + 1;

@neverInline
int nestedCall(int value) => square(square(value));

@neverInline
String optionalPositional(String name, [String greeting = 'Hello']) => '$greeting, $name';

@neverInline
String callWithOptionalPositional(String name, bool formal) =>
    formal ? optionalPositional(name, 'Good day') : optionalPositional(name);

class NoArgRunner {
  @neverInline
  int run() => 7;
}

@neverInline
int callNoArgRunner() => NoArgRunner().run();

@neverInline
double optionalDouble(double first, [double second = 2.0]) => first + second;

@neverInline
double callOptionalDouble(double first) => optionalDouble(first);

@neverInline
String namedParameters({required String name, int age = 30, String? city}) => '$name, $age, $city';

@neverInline
String callWithNamedParameters(String name, String city, bool detailed) =>
    detailed ? namedParameters(name: name, age: 40, city: city) : namedParameters(name: name);

@neverInline
String namedArgumentsThatEveryCallPasses(String text) =>
    text.splitMapJoin(RegExp(r'\d+'), onNonMatch: (between) => between.toUpperCase(), onMatch: (number) => '<${number[0]}>');

@neverInline
String positionalDefaults(String name, [int count = 2, Object? extra = 5]) => '$name, $count, $extra';

@neverInline
Function tearOffWithPositionalDefaults() => positionalDefaults;

@neverInline
String errorWithAdvice(Object error, [String? advice]) => advice == null ? '$error' : '$error: $advice';

@neverInline
String Function(Object, [String?]) tearOffOfErrorWithAdvice() => errorWithAdvice;

@neverInline
String errorWithCause(String error, [StateError? cause]) => cause == null ? error : '$error: ${cause.message}';

@neverInline
String Function(String, [StateError?]) tearOffOfErrorWithCause() => errorWithCause;

@neverInline
String namedDefaults({Flavor flavor = Flavor.production, Duration timeout = const Duration(seconds: 30)}) => '$flavor, $timeout';

@neverInline
Function tearOffWithNamedDefaults() => namedDefaults;

// Long enough for stack slots more than 0x100 below the frame pointer, which Dart reaches through a register.
@neverInline
String manyNamedParameters({
  String hydrogen = 'H', String helium = 'He', String lithium = 'Li', String beryllium = 'Be', String boron = 'B',
  String carbon = 'C', String nitrogen = 'N', String oxygen = 'O', String fluorine = 'F', String neon = 'Ne',
  String sodium = 'Na', String magnesium = 'Mg', String aluminium = 'Al', String silicon = 'Si', String phosphorus = 'P',
  String sulfur = 'S', String chlorine = 'Cl', String argon = 'Ar', String potassium = 'K', String calcium = 'Ca',
  String scandium = 'Sc', String titanium = 'Ti', String vanadium = 'V', String chromium = 'Cr', String manganese = 'Mn',
  String iron = 'Fe', String cobalt = 'Co', String nickel = 'Ni', String copper = 'Cu', String zinc = 'Zn',
  String gallium = 'Ga', String germanium = 'Ge', String arsenic = 'As', String selenium = 'Se', String bromine = 'Br',
  String krypton = 'Kr',
}) =>
    [
      hydrogen, helium, lithium, beryllium, boron, carbon, nitrogen, oxygen, fluorine, neon, sodium, magnesium, aluminium,
      silicon, phosphorus, sulfur, chlorine, argon, potassium, calcium, scandium, titanium, vanadium, chromium, manganese, iron,
      cobalt, nickel, copper, zinc, gallium, germanium, arsenic, selenium, bromine, krypton,
    ].join(' ');

@neverInline
bool isUnchanged(Object? alias) => alias == unchanged;

@neverInline
String exclaim(String text) => '$text!';

@neverInline
String callOfTornOffFunction(String text) => exclaim(text);

@neverInline
String Function(String) tearOffOfCalledFunction() => exclaim;

@neverInline
String unusedPositional(String first, String second, String unused) => '$first-$second';

@neverInline
String unusedNamed({required String first, required String second, required String unused}) => '$first-$second';

@neverInline
String unusedInTearOff(String first, String second, String unused) => '$first-$second';

abstract class Describer {
  String describe(String first, String second, String third);
  String describeBriefly(String first, {String? second});
}

class DescriberUsingAll implements Describer {
  @override
  @neverInline
  String describe(String first, String second, String third) => '$first-$second-$third';

  @override
  @neverInline
  String describeBriefly(String first, {String? second}) => '$first-$second';
}

class DescriberUsingTwo implements Describer {
  @override
  @neverInline
  String describe(String first, String second, String third) => '$first+$second';

  @override
  @neverInline
  String describeBriefly(String first, {String? second}) => '$first+$second';
}

class DescriberUsingLast implements Describer {
  @override
  @neverInline
  String describe(String first, String second, String third) => '...$third';

  @override
  @neverInline
  String describeBriefly(String first, {String? second}) => '$first...';
}

class BriefDescriber implements Describer {
  @override
  @neverInline
  String describe(String first, String second, String third) => 'only $second';

  @override
  @neverInline
  String describeBriefly(String first, {String? second}) => 'only $first';
}

class DescriberPassingOn implements Describer {
  final Describer next;
  DescriberPassingOn(this.next);

  @override
  @neverInline
  String describe(String first, String second, String third) => next.describe(first, second, third);

  @override
  @neverInline
  String describeBriefly(String first, {String? second}) => next.describeBriefly(first, second: second);
}

@neverInline
String argumentOfUnusedParameter(DescriberUsingLast describer, String second) => describer.describe('first', second, 'third');

/// Called from the app's build method, so that the compiler sees every call of these functions and drops their unused parameters.
String exerciseUnusedParameters(String seed) {
  final first = '$seed.1';
  final second = '$seed.2';
  final third = '$seed.3';
  final Function tornOff = unusedInTearOff;
  final describers = <Describer>[DescriberUsingAll(), DescriberUsingTwo()];
  final described = describers[seed.length % 2].describe(first, second, third);
  return [
    unusedPositional(first, second, third),
    unusedNamed(first: first, second: second, unused: third),
    tornOff(first, second, third) as String,
    described,
  ].join(',');
}

@neverInline
int recursion(int n) => n <= 1 ? 1 : n * recursion(n - 1);

@neverInline
T firstOf<T>(List<T> items) => items.first;

@neverInline
T typeArgumentPassedOn<T>(List<T> items) => firstOf<T>(items);

@neverInline
Map<String, T> typeArgumentInMapTypePassedOn<T>(List<Map<String, T>> maps) => firstOf<Map<String, T>>(maps);

@neverInline
Iterable<T> typeArgumentWithBoundPassedOn<T extends Object>(Iterable<Object?> items) => items.whereType<T>();

@neverInline
T largest<T extends Comparable<T>>(T a, T b) => a.compareTo(b) >= 0 ? a : b;

@neverInline
int applyFunction(int Function(int) function, int value) => function(value);

@neverInline
int? nullableFunctionCall(int Function(int)? function) => function?.call(1);

@neverInline
String functionCallWithNamedArgument(String Function(int count, {String? other}) plural, int count) => plural(count, other: 'files');

@neverInline
String functionCallWithTypeArgument(T Function<T>(T) function, String text) => function<String>(text);

@neverInline
int localFunction(int value) {
  int twice(int x) => x * 2;
  return twice(value) + twice(value + 1);
}

@neverInline
String request(String method, String path, String? fingerprint) =>
    fingerprint == null ? '$method $path' : '$method $path?fingerprint=$fingerprint';

@neverInline
String namedParameterPassedOn(String path, {String? fingerprint}) => request('GET', path, fingerprint);

@neverInline
String callWithNamedParameterPassedOn(String path, String fingerprint, bool registered) =>
    registered ? namedParameterPassedOn(path, fingerprint: fingerprint) : namedParameterPassedOn(path);

@neverInline
String historyEntry(String id, String fileName, String fileType, String? path, bool savedToGallery, bool isMessage, int fileSize, String senderAlias) =>
    '$id $fileName $fileType $path $savedToGallery $isMessage $fileSize $senderAlias';

@neverInline
String callWithEightArguments(String id, String fileName, String path, int fileSize, String senderAlias, bool isMessage) => isMessage
    ? historyEntry(id, fileName, 'text', null, false, true, fileSize, senderAlias)
    : historyEntry(id, fileName, 'image', path, true, false, fileSize, senderAlias);

@neverInline
String historyEntryWithProgress(
        String id, String fileName, String fileType, String path, int fileSize, String senderAlias, double progress, bool isMessage) =>
    '$id $fileName $fileType $path $fileSize $senderAlias $progress $isMessage';

class VolumeMeter {
  @neverInline
  String withNamedParameter(String channel, double volume, {String? device}) => '$channel $volume $device';

  @neverInline
  String withOptionalPositional(String channel, double volume, [String unit = 'dB']) => '$channel $volume $unit';

  @neverInline
  String range({int quietest = -60, int loudest = 0}) => '$quietest to $loudest';

  // Has the same machine code as range.
  @neverInline
  static String defaultRange({int quietest = -60, int loudest = 0}) => '$quietest to $loudest';
}

@neverInline
String callWithDoubleAndNamedArgument(VolumeMeter meter, String channel, double volume, String device, bool detailed) =>
    detailed ? meter.withNamedParameter(channel, volume, device: device) : meter.withNamedParameter(channel, volume);

@neverInline
String callWithDoubleAndOptionalPositional(VolumeMeter meter, String channel, double volume, String unit, bool detailed) =>
    detailed ? meter.withOptionalPositional(channel, volume, unit) : meter.withOptionalPositional(channel, volume);

@neverInline
Object callWithCastInt(List<Object> items, Object index) => items.elementAt(index as int);

@neverInline
String callThroughInterface(Describer describer, String first, String second) => describer.describeBriefly(first, second: second);

@neverInline
String callOfOverridePassingArgumentsOn(DescriberPassingOn describer, String first, String second) => describer.describeBriefly(first, second: second);

@neverInline
String callOfOverrideIgnoringNamedParameter(DescriberUsingLast describer, String first, String second, bool detailed) =>
    detailed ? describer.describeBriefly(first, second: second) : describer.describeBriefly(first);

@neverInline
String callOmittingIgnoredParameter(BriefDescriber describer, String first) => describer.describeBriefly(first);

@neverInline
String callsOfMergedStaticAndInstanceMethod(VolumeMeter meter, int quietest, int loudest) =>
    [
      VolumeMeter.defaultRange(), VolumeMeter.defaultRange(quietest: quietest, loudest: loudest),
      meter.range(), meter.range(quietest: quietest, loudest: loudest),
    ].join(', ');

@neverInline
String arrowFunction(String name) => name.isEmpty ? 'anonymous' : name;

@neverInline
void printMessage(String message) {
  print('Message: $message');
}

@neverInline
void voidFunction(List<String> log, String message) {
  log.add(message);
}

final uniqueNames = <String>{};

@neverInline
void voidArrowFunction(String name) => uniqueNames.add(name);

@neverInline
Set<String> tearOffOfVoidArrowFunction(List<String> names) {
  names.forEach(voidArrowFunction);
  return uniqueNames;
}

var secondsWaited = 0.0;

@neverInline
double addToSecondsWaited(double seconds) => secondsWaited += seconds;

@neverInline
void voidArrowFunctionWithDouble(double seconds) => addToSecondsWaited(seconds);

@neverInline
double tearOffOfVoidArrowFunctionWithDouble(List<double> delays) {
  delays.forEach(voidArrowFunctionWithDouble);
  return secondsWaited;
}

@neverInline
List<int> cascade(int a, int b) => <int>[]
  ..add(a)
  ..add(b)
  ..sort();

@neverInline
bool comesBefore(Comparable<Object> first, Object second) => first.compareTo(second) < 0;

@neverInline
bool intPassedAsObject(int first, Object second) => comesBefore(first, second);

@neverInline
String describeVolume(double volume) => 'volume $volume';

@neverInline
String conditionalDoubleAsArgument(bool isInverted, double volume) => describeVolume(isInverted ? -volume : volume);

@neverInline
int privateMethodOfOtherLibrary(bool isScanning) {
  final notifier = ScanNotifier();
  notifier.isScanning = isScanning;
  notifier.isScanning = isScanning;
  notifier.isScanning = !isScanning;
  notifier.isScanning = isScanning;
  return notifier.scanCount;
}

@neverInline
String privateFunctionOfOtherLibrary(String app, String page) => windowTitle(app, page);

@neverInline
bool tearOffOfPrivateFunctionOfOtherLibrary() => isTitleFormatter(titleFormatter);

@entryPoint
void exerciseFunctions() {
  use(callFunction(unknown()));
  use(nestedCall(unknown()));
  use(callWithOptionalPositional(unknown(), unknown()));
  use(callNoArgRunner());
  use(callOptionalDouble(unknown()));
  use(callWithNamedParameters(unknown(), unknown(), unknown()));
  use(namedArgumentsThatEveryCallPasses(unknown()));
  use(positionalDefaults(unknown()));
  use(tearOffWithPositionalDefaults());
  use(errorWithAdvice(unknown(), unknown()));
  use(tearOffOfErrorWithAdvice());
  use(errorWithCause(unknown(), unknown()));
  use(tearOffOfErrorWithCause());
  use(namedDefaults());
  use(tearOffWithNamedDefaults());
  use(manyNamedParameters);
  use(isUnchanged(unknown()));
  use(callOfTornOffFunction(unknown()));
  use(tearOffOfCalledFunction());
  use(argumentOfUnusedParameter(DescriberUsingLast(), unknown()));
  use(recursion(unknown()));
  use(firstOf(unknown()));
  use(typeArgumentPassedOn<String>(unknown()));
  use(typeArgumentInMapTypePassedOn<int>(unknown()));
  use(typeArgumentWithBoundPassedOn<String>(unknown()));
  use(largest<String>(unknown(), unknown()));
  use(applyFunction(unknown(), unknown()));
  use(nullableFunctionCall(unknown()));
  use(functionCallWithNamedArgument(unknown(), unknown()));
  use(functionCallWithTypeArgument(unknown(), unknown()));
  use(localFunction(unknown()));
  use(callWithNamedParameterPassedOn(unknown(), unknown(), unknown()));
  use(callWithEightArguments(unknown(), unknown(), unknown(), unknown(), unknown(), unknown()));
  use(historyEntryWithProgress(unknown(), unknown(), unknown(), unknown(), unknown(), unknown(), unknown(), unknown()));
  use(callWithDoubleAndNamedArgument(VolumeMeter(), unknown(), unknown(), unknown(), unknown()));
  use(callWithDoubleAndOptionalPositional(VolumeMeter(), unknown(), unknown(), unknown(), unknown()));
  use(callWithCastInt(unknown(), unknown()));
  use(callWithCastInt);
  use(callThroughInterface(DescriberUsingAll(), unknown(), unknown()));
  use(callThroughInterface(DescriberUsingLast(), unknown(), unknown()));
  use(callOfOverridePassingArgumentsOn(DescriberPassingOn(unknown()), unknown(), unknown()));
  use(callOfOverrideIgnoringNamedParameter(DescriberUsingLast(), unknown(), unknown(), unknown()));
  use(callOmittingIgnoredParameter(BriefDescriber(), unknown()));
  use(callThroughInterface(BriefDescriber(), unknown(), unknown()));
  use(callsOfMergedStaticAndInstanceMethod(VolumeMeter(), unknown(), unknown()));
  use(arrowFunction(unknown()));
  use(conditionalDoubleAsArgument(unknown(), unknown()));
  printMessage(unknown());
  voidFunction(unknown(), unknown());
  use(tearOffOfVoidArrowFunction(unknown()));
  use(tearOffOfVoidArrowFunctionWithDouble(unknown()));
  use(cascade(unknown(), unknown()));
  use(comesBefore(unknown(), unknown()));
  use(intPassedAsObject(unknown(), unknown()));
  use(privateMethodOfOtherLibrary(unknown()));
  use(privateFunctionOfOtherLibrary(unknown(), unknown()));
  use(tearOffOfPrivateFunctionOfOtherLibrary());
  use(isTitleFormatter(unknown()));
}
