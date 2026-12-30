import 'classes.dart';
import 'support.dart';

class ApiRoutes {
  static final prepareUpload = (String scheme, String ip) => '$scheme://$ip:8080/api/localsend/v2/prepare-upload';
}

@neverInline
String closureInStaticField(String scheme, String ip) => ApiRoutes.prepareUpload(scheme, ip);

final closureInTopLevelVariable = (int value) => value * 2;

@neverInline
int callClosureInTopLevelVariable(int value) => closureInTopLevelVariable(value);

@neverInline
int Function(int) closureWithoutCaptures() => (int value) => value + 1;

@neverInline
int Function(int) closureCapturingParameter(int amount) => (int value) => value + amount;

@neverInline
double Function(double) closureCapturingDouble(double factor) => (double value) => value * factor;

@neverInline
String Function(String) closureCapturingOptionThatNobodySets({String? folder, bool isShared = false}) => (name) {
  if (isShared) folder = 'shared';
  return pathInFolder(folder, name);
};

@neverInline
String pathInFolder(String? folder, String name) => folder == null ? name : '$folder/$name';

class Context {
  Context(this.name);

  final String name;
}

@neverInline
String Function() closureCapturingObjectOfClassContext(String name) {
  final context = Context(name);
  use(context);
  return () => context.name;
}

@neverInline
void Function(String) closureSettingField(ThemeDescription description) => (name) => description.name = name;

@neverInline
void Function(String) closureCallingOptionalCallback(void Function(String)? onRenamed) =>
    (name) => onRenamed != null ? onRenamed(name) : () {};

@neverInline
int Function() closureCapturingLocal(int start) {
  var count = start;
  return () => ++count;
}

@neverInline
String Function() closureChangingCapturedIntInLoop(int separator, String text) {
  var index = 0;
  return () {
    final start = index;
    while (index < text.length && text.codeUnitAt(index) != separator) {
      index++;
    }
    return text.substring(start, index++);
  };
}

@neverInline
String capturedIntReadBeforeChange() {
  var count = unknown<int>();
  use(() => count);
  final oldCount = count;
  use(_countText(oldCount));
  count = unknown<int>();
  return _countText(oldCount);
}

@neverInline
String _countText(int count) => 'Count: $count';

@neverInline
String capturedTextReadBeforeChange(bool isRenamed) {
  var name = unknown<String>();
  use(() => name);
  var oldName = 'unchanged';
  if (isRenamed) {
    oldName = name;
    name = 'renamed';
  }
  use(oldName);
  return oldName;
}

@neverInline
String capturedTextInterpolatedBeforeChange(String newName) {
  var name = unknown<String>();
  use(() => name);
  final message = 'Renamed $name to $newName';
  name = newName;
  return message;
}

@neverInline
String fieldOfCapturedObjectReadBeforeChange(HttpAddress address) {
  use(() => address);
  final oldIp = address.ip;
  address = HttpAddress('0.0.0.0', 53317);
  return oldIp;
}

@neverInline
String capturedVariableReadBeforeAnotherIsSet(String previousIp, String currentIp) {
  use(() => currentIp = previousIp);
  previousIp = currentIp;
  return currentIp;
}

@neverInline
List<int Function()> closuresCapturingLoopVariable(int count) {
  final closures = <int Function()>[];
  for (var index = 0; index < count; index++) {
    closures.add(() => index * 10);
  }
  return closures;
}

@neverInline
List<int Function()> closuresCapturingLoopVariableAndParameter(int count, int firstPort) {
  final closures = <int Function()>[];
  for (var index = 0; index < count; index++) {
    closures.add(() => firstPort + index);
  }
  return closures;
}

@neverInline
Map<String, String> loopElementCapturedByClosure(Map<String, String> settings) {
  final trimmedSettings = <String, String>{};
  for (final setting in settings.entries) {
    trimmedSettings.putIfAbsent(setting.key, () => setting.value.trim());
  }
  return trimmedSettings;
}

@neverInline
List<String?> loopVariableOnlySetByClosure(Map<String, List<String>> filesOfFolder) {
  final lastFiles = <String?>[];
  for (final folder in filesOfFolder.entries) {
    String? lastFile;
    folder.value.forEach((file) => lastFile = file);
    lastFiles.add(lastFile);
  }
  return lastFiles;
}

@preferInline
bool Function(String) _isTheme(String theme) => (String name) => name == theme;

@neverInline
bool Function(String) closureCapturingInlinedParameter(String theme) => _isTheme(theme);

@neverInline
bool Function(String) closureCapturingInlinedText(String theme) => _isTheme('$theme mode');

@neverInline
List<bool Function(String)> closuresCapturingInlinedParameters(String theme, String otherTheme) => [_isTheme(theme), _isTheme(otherTheme)];

@entryPoint
@preferInline
bool Function(String) _isLanguage(String language) => (String name) => name == language;

@neverInline
bool Function(String) closureOfInlinedFunctionWithItsOwnCode(String language) => _isLanguage(language);

class Language {
  Language(this.code);

  final String code;

  @entryPoint
  @preferInline
  bool Function(String) matcher() => (String name) => name == code;

  @neverInline
  bool Function(String) closureOfInlinedMethodOfAnotherObject(Language other) => other.matcher();
}

class Counter {
  int count = 0;

  @neverInline
  void Function() incrementer() => () => count++;

  @neverInline
  int Function() distanceToLargest(Counter other) {
    var largest = this;
    use(() => largest.count);
    if (other.count > count) largest = other;
    return () => largest.count - count;
  }
}

@neverInline
void Function() closureCapturingThis() => Counter().incrementer();

@neverInline
List<int Function(int)> localFunctionTornOffTwice() {
  int negate(int value) => -value;
  return [negate, negate];
}

@neverInline
List<String Function()> capturingLocalFunctionTornOffTwice() {
  final name = unknown<String>();
  String greet() => 'Hello $name';
  return [greet, greet];
}

@neverInline
Future<void> localFunctionCalledInCatch(void Function(String) send, Future<int> size) async {
  void sendFailure(Object error) => send('Failed: $error');
  try {
    send('${await size} bytes');
  } catch (error) {
    sendFailure(error);
  }
}

@neverInline
bool Function(String) localFunctionsWithTheSameName(String theme, bool isInverted) {
  if (isInverted) {
    bool matches(String name) => name != theme;
    return matches;
  }
  bool matches(String name) => name == theme;
  return matches;
}

@neverInline
String labelOrOffset(String? labelText, int offset) => labelText ?? 'at $offset';

@neverInline
String Function(int, double, {String? labelText}) closurePassingOnNamedParameter() =>
    (offset, height, {labelText}) => labelOrOffset(labelText, offset);

@neverInline
double Function(double) Function(double) closureCapturingDoubleParameterOfClosure() => (double a) => (double b) => a * b;

@neverInline
int Function(int) Function(int) closureReturningClosure() => (int a) => (int b) => a * b;

@neverInline
Future<int> Function(int) asyncClosure() => (int value) async => value * 2;

@neverInline
T Function(T) genericClosure<T>() => (T value) => value;

@neverInline
T Function(T?) genericClosureCapturingParameter<T>(T fallback) => (T? value) => value ?? fallback;

@neverInline
dynamic Function() closurePassingOnTypeArgument<T>(Function function) => () => function<T>();

@neverInline
int Function(int, int) staticTearOff() => _add;

int _add(int a, int b) => a + b;

@neverInline
int Function(int) genericFunctionTearOff() => _identity;

T _identity<T>(T value) => value;

@neverInline
String? Function(String) instanceTearOff() => Settings().valueOf;

@neverInline
Settings Function() constructorTearOff() => Settings.new;

abstract class FileNamer {
  String nameOf(String title);
}

class TextFileNamer extends FileNamer {
  @override
  @neverInline
  String nameOf(String title) => '$title.txt';
}

class ImageFileNamer extends FileNamer {
  @override
  @neverInline
  String nameOf(String title) => '$title.png';
}

class VideoFileNamer extends FileNamer {
  @override
  @neverInline
  String nameOf(String title) => '$title.mp4';
}

@neverInline
String overriddenMethodCall(FileNamer namer, String title) => namer.nameOf(title);

@neverInline
String Function(String) overriddenMethodTearOff(FileNamer namer) => namer.nameOf;

class SettingsField {
  final String key;
  final String? Function(Settings, String) read;

  const SettingsField(this.key, this.read);
}

String? _readSetting(Settings settings, String key) => settings.valueOf(key);

@neverInline
String describeSetting(Settings settings, SettingsField field) => '${field.key}: ${field.read(settings, field.key)}';

@neverInline
String tearOffInConstObject(Settings settings) => describeSetting(settings, const SettingsField('theme', _readSetting));

@neverInline
String untypedFunctionCall(Function address) => address('https', '0.0.0.0', port: 8080);

@entryPoint
void exerciseClosures() {
  use(closureInStaticField(unknown(), unknown()));
  use(callClosureInTopLevelVariable(unknown()));
  use(closureWithoutCaptures());
  use(closureCapturingParameter(unknown()));
  use(closureCapturingDouble(unknown()));
  use(closureCapturingOptionThatNobodySets());
  use(pathInFolder(unknown(), unknown()));
  use(closureCapturingObjectOfClassContext(unknown()));
  use(closureSettingField(ThemeDescription()));
  use(closureCallingOptionalCallback(unknown()));
  use(closureCapturingLocal(unknown()));
  use(closureChangingCapturedIntInLoop(unknown(), unknown()));
  use(capturedIntReadBeforeChange());
  use(capturedTextReadBeforeChange(unknown()));
  use(capturedTextInterpolatedBeforeChange(unknown()));
  use(fieldOfCapturedObjectReadBeforeChange(HttpAddress(unknown(), unknown())));
  use(capturedVariableReadBeforeAnotherIsSet(unknown(), unknown()));
  use(closuresCapturingLoopVariable(unknown()));
  use(closuresCapturingLoopVariableAndParameter(unknown(), unknown()));
  use(loopElementCapturedByClosure(unknown()));
  use(loopVariableOnlySetByClosure(unknown()));
  use(closureCapturingInlinedParameter(unknown()));
  use(closureCapturingInlinedText(unknown()));
  use(closuresCapturingInlinedParameters(unknown(), unknown()));
  use(closureOfInlinedFunctionWithItsOwnCode(unknown()));
  use(Language(unknown()).closureOfInlinedMethodOfAnotherObject(Language(unknown())));
  use(closureCapturingThis());
  use(unknown<Counter>().distanceToLargest(unknown()));
  use(localFunctionTornOffTwice());
  use(capturingLocalFunctionTornOffTwice());
  use(localFunctionCalledInCatch(unknown(), unknown()));
  use(localFunctionsWithTheSameName(unknown(), unknown()));
  use(closurePassingOnNamedParameter());
  use(closureCapturingDoubleParameterOfClosure());
  use(closureReturningClosure());
  use(asyncClosure());
  use(genericClosure());
  use(genericClosureCapturingParameter<String>(unknown()));
  use(closurePassingOnTypeArgument<int>(unknown()));
  use(staticTearOff());
  use(genericFunctionTearOff());
  use(instanceTearOff());
  use(constructorTearOff());
  for (final namer in [TextFileNamer(), ImageFileNamer(), VideoFileNamer()]) {
    use(overriddenMethodCall(namer, unknown()));
    use(overriddenMethodTearOff(namer));
  }
  use(describeSetting(Settings(), unknown()));
  use(tearOffInConstObject(Settings()));
  use(untypedFunctionCall(unknown()));
}
