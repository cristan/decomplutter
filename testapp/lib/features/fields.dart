import 'dart:math';

import 'classes.dart';
import 'type_system.dart';
import 'enums.dart';
import 'support.dart';

final startTime = DateTime.now();

final defaultThemeSentence = 'The default theme is ${extensionGetter()}';

final logarithmOf10 = log(10);

var counter = 0;

@neverInline
DateTime topLevelFinalWithInitializer() => startTime;

@neverInline
String topLevelFinalWithCallInInitializer() => defaultThemeSentence;

@neverInline
int topLevelFinalDouble(double number) => (log(number) / logarithmOf10).floor();

@neverInline
int topLevelVariableIncrement() => ++counter;

final darkShades = ['black', 'grey'];

final lightShades = ['white', 'silver'];

@neverInline
List<String> shadesOfTheme(bool isDark) => isDark ? darkShades : lightShades;

var builtShadeCount = 0;

final customShades = buildShades();

List<String> buildShades() {
  builtShadeCount++;
  return ['red'];
}

String? chosenShade;

@neverInline
void buildCustomShades(String? shade) {
  chosenShade = shade;
  use(chosenShade);
  if (chosenShade == null) customShades;
}

const builtFlavor = Flavor.production;

class AppConfig {
  static Flavor? flavor;
  static late Map<String, dynamic> config;
  static final instance = AppConfig._();
  static int launches = 0;

  AppConfig._();

  @neverInline
  static dynamic get theme => config['theme'];

  @neverInline
  static dynamic get language => config['language'];

  @neverInline
  static void setEnvironment(String theme) {
    flavor = Flavor.production;
    config = {'theme': theme, 'language': 'en'};
  }

  @neverInline
  bool isProduction() => builtFlavor == Flavor.production;

  @neverInline
  String callOfMethodThatOnlyReturnsTrue(String app) => isProduction() ? app : '$app (test)';
}

@neverInline
String staticFieldAssignment(String theme) {
  AppConfig.setEnvironment(theme);
  return '${AppConfig.theme} ${AppConfig.language}';
}

@neverInline
dynamic staticGetter() => AppConfig.theme;

@neverInline
Flavor? staticFieldRead() => AppConfig.flavor;

@neverInline
AppConfig staticFinalSingleton() => AppConfig.instance;

@neverInline
int staticFieldIncrement() => AppConfig.launches += 1;

@neverInline
int staticFieldPostIncrement() => AppConfig.launches++;

double timeDilation = 1.0;

@neverInline
void setTimeDilation(double factor) {
  timeDilation = factor;
}

@neverInline
bool timeIsDilated() => timeDilation != 1.0;

double? screenWidth;

@neverInline
void setScreenWidth(double width) {
  screenWidth = width;
}

@neverInline
double marginOfScreen() => screenWidth! * 0.02;

class Countdown {
  int seconds = unknown();
  Object? label;
  int? limit;

  @neverInline
  void restart() => seconds = 10;

  @neverInline
  void intFieldUsedAfterChange() {
    final secondsBefore = seconds;
    use(secondsBefore);
    restart();
    use(secondsBefore);
  }

  @neverInline
  double doubleReturnedAfterFieldAssignment(Object newLabel) {
    final minutes = seconds / 60;
    label = newLabel;
    return minutes;
  }

  @neverInline
  double doubleReturnedAfterIntAssignment(int newLimit) {
    final minutes = seconds / 60;
    limit = newLimit;
    return minutes;
  }
}

class RetryPolicy {
  int attempts;
  int? delay;

  RetryPolicy(this.attempts, this.delay);

  @neverInline
  List<int?> toList() => [attempts, delay];
}

@neverInline
List<int?> intsPassedToConstructor() => RetryPolicy(3, 250).toList();

class ThemeService {
  final Settings settings;

  ThemeService(this.settings);

  @neverInline
  String? methodCallOnObjectInField() => settings.valueOf('theme');
}

@neverInline
void fieldOfParameterAssignment(Countdown countdown, Object newLabel) {
  countdown.label = newLabel;
  countdown.restart();
}

class StatusTexts {
  // dart format off
  @pragma('vm:entry-point')
  String? s100, s101, s102, s103, s104,
      s200, s201, s202, s203, s204, s205, s206, s207, s208, s226,
      s300, s301, s302, s303, s304, s305, s306, s307, s308,
      s400, s401, s402, s403, s404, s405, s406, s407, s408, s409, s410, s411, s412, s413, s414, s415, s416, s417, s418,
      s421, s422, s423, s424, s425, s426, s428, s429, s431, s451,
      s500, s501, s502, s503, s504, s505, s506, s507, s508, s510, s511;
  // dart format on
}

@neverInline
StatusTexts setFieldAtLargeOffset(StatusTexts texts, String text) => texts..s511 = text;

@neverInline
String? fieldAtLargeOffset(StatusTexts texts) => texts.s511;

class LabelledCountdown extends Countdown {
  @neverInline
  void fieldOfSuperclassAssignment(Object newLabel) {
    restart();
    label = newLabel;
  }
}

final settings = Settings();

@neverInline
String? topLevelFinalsReadInARow() => settings.valueOf(defaultThemeSentence);

@neverInline
Box<double> doubleInFieldOfGenericClass(double number) => Box(number / 2);

class SquareBox extends Box<Square> {
  SquareBox(super.value);

  @neverInline
  double objectInFieldOfGenericClass() => value.side;
}

@neverInline
double doubleReturnedAfterObjectRead(Box<Square> box) {
  final half = box.value.side / 2;
  if (half <= 0) {
    return 1;
  }
  return half;
}

@neverInline
String privateLateFieldOfOtherLibrary(Notifier notifier) => notifier.state;

@neverInline
void privateStaticFieldOfOtherLibraryAssignment(PlatformInterface platform) => PlatformInterface.instance = platform;

class ReceivedFile {
  ReceivedFile(this.name, this.size, this.sender, this.path);

  String name;
  int? size;
  String sender;
  Object? path;

  @neverInline
  List<Object?> toList() => [name, size, sender, path];
}

class FileTransfer {
  double progress = 0;
}

@neverInline
FileTransfer createWithZeroInFieldOfUnknownType() => FileTransfer();

@neverInline
void assignZeroToFieldOfUnknownType(FileTransfer transfer) => transfer.progress = 0;

@neverInline
double addToProgress(FileTransfer transfer, double part) => transfer.progress += part;

class FileDownload {
  FileDownload(this.progress);

  double progress;
  ReceivedFile? file;
  double? fraction;

  @neverInline
  double nullableDoubleReadAfterAssignment(int received, int total) {
    fraction = received / total;
    use(this);
    return fraction! * 100;
  }

  @neverInline
  double doubleReturnedAfterNewObjectAssignment(String name, double part) {
    final progressBefore = progress;
    file = ReceivedFile(name, null, 'Pixel', null);
    progress = progressBefore + part;
    return progressBefore;
  }

  @neverInline
  double doubleForwardedByOnlyCaller(String name, double part) {
    final progressBefore = progress;
    file = ReceivedFile(name, null, 'Pixel', null);
    progress = progressBefore - part;
    return progressBefore;
  }

  @neverInline
  double callReturningDouble(String name, double part) => doubleForwardedByOnlyCaller(name, part);
}

class Installation {
  Installation(this.app, this.step, this.file);

  String app;
  int? step;
  ReceivedFile? file;

  @neverInline
  void show() => use([app, step, file]);
}

@neverInline
void fieldsAssignedAroundCall(Installation installation, Object path) {
  installation.step = 1;
  installation.show();
  installation.step = 2;
  installation.file!.path = path;
}

@neverInline
Notifier lateFieldOfNewObjectAssignedAfterCall(String state) {
  final notifier = Notifier();
  use(notifier);
  notifier.state = state;
  return notifier;
}

@neverInline
Installation fieldAssignedAfterCallOnNewObject(String app, ReceivedFile file) {
  final installation = Installation(app, 1, null);
  installation.show();
  installation.file = file;
  return installation;
}

@neverInline
Installation fieldOfNewObjectAssignedOnOnePath(String app, ReceivedFile file) {
  final installation = Installation(app, 1, null);
  if (file.path != null) {
    installation.file = file;
  }
  return installation;
}

@entryPoint
void exerciseFields() {
  use(RetryPolicy(unknown(), unknown()).toList());
  use(intsPassedToConstructor());
  final themeService = ThemeService(Settings());
  use(themeService.methodCallOnObjectInField());
  use(topLevelFinalWithInitializer());
  use(topLevelFinalWithCallInInitializer());
  use(shadesOfTheme(unknown()));
  buildCustomShades(unknown());
  use(builtShadeCount);
  use(topLevelFinalDouble(unknown()));
  use(topLevelVariableIncrement());
  use(staticFieldAssignment(unknown()));
  use(staticGetter());
  use(staticFieldRead());
  use(staticFinalSingleton());
  use(staticFinalSingleton().callOfMethodThatOnlyReturnsTrue(unknown()));
  use(staticFieldIncrement());
  use(staticFieldPostIncrement());
  setTimeDilation(unknown());
  use(timeIsDilated());
  setScreenWidth(unknown());
  use(marginOfScreen());
  final countdown = Countdown();
  countdown.intFieldUsedAfterChange();
  use(countdown.doubleReturnedAfterFieldAssignment(unknown()));
  use(countdown.label);
  fieldOfParameterAssignment(countdown, unknown());
  use(countdown.label);
  final labelledCountdown = LabelledCountdown()..fieldOfSuperclassAssignment(unknown());
  use(labelledCountdown.label);
  use(countdown.doubleReturnedAfterIntAssignment(unknown()));
  use(countdown.limit);
  use(fieldAssignedAfterCallOnNewObject(unknown(), unknown()));
  use(fieldOfNewObjectAssignedOnOnePath(unknown(), unknown()));
  final file = ReceivedFile(unknown(), unknown(), unknown(), unknown());
  fieldsAssignedAroundCall(Installation(unknown(), unknown(), file), unknown());
  use(file.toList());
  final transfer = createWithZeroInFieldOfUnknownType();
  use(addToProgress(transfer, unknown()));
  assignZeroToFieldOfUnknownType(transfer);
  use(addToProgress(transfer, unknown()));
  use(topLevelFinalsReadInARow());
  final download = FileDownload(unknown());
  use(download.doubleReturnedAfterNewObjectAssignment(unknown(), unknown()));
  use(download.callReturningDouble(unknown(), unknown()));
  use(download.progress);
  use(download.file);
  use(doubleReturnedAfterObjectRead(Box(Square(unknown()))));
  use(doubleInFieldOfGenericClass(unknown()));
  use(SquareBox(Square(unknown())).objectInFieldOfGenericClass());
  use(FileDownload(unknown()).nullableDoubleReadAfterAssignment(unknown(), unknown()));
  use(setFieldAtLargeOffset);
  use(setFieldAtLargeOffset(StatusTexts(), unknown()));
  use(fieldAtLargeOffset);
  use(fieldAtLargeOffset(StatusTexts()));
  use(privateLateFieldOfOtherLibrary(Notifier()..state = unknown()));
  use(lateFieldOfNewObjectAssignedAfterCall(unknown()));
  privateStaticFieldOfOtherLibraryAssignment(unknown());
  use(PlatformInterface.instance);
}
