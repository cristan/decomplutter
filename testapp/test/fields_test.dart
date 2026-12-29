import 'package:test/test.dart';
import 'package:testapp/features/enums.dart';
import 'package:testapp/features/fields.dart';
import 'package:testapp/features/type_system.dart';

void main() {
  test('field at an offset above 255', () {
    final texts = setFieldAtLargeOffset(StatusTexts(), 'Network Authentication Required');
    expect(fieldAtLargeOffset(texts), 'Network Authentication Required');
  });

  test('halves the side of a square, or gives 1 when the half is zero or less', () {
    expect(doubleReturnedAfterObjectRead(Box(Square(0.5))), 0.25);
    expect(doubleReturnedAfterObjectRead(Box(Square(-0.5))), 1.0);
    expect(doubleReturnedAfterObjectRead(Box(Square(-0.0))), 1.0);
    expect(doubleReturnedAfterObjectRead(Box(Square(double.nan))).isNaN, true);
  });

  test('double or another object in the field of a generic class', () {
    expect(doubleInFieldOfGenericClass(0.5).value, 0.25);
    expect(SquareBox(Square(0.5)).objectInFieldOfGenericClass(), 0.5);
  });

  test('nullable double read after its assignment', () {
    expect(FileDownload(0.5).nullableDoubleReadAfterAssignment(512, 2048), 25.0);
  });

  test('returns the double instead of the new object that is only assigned to a field', () {
    final download = FileDownload(0.25);
    expect(download.doubleReturnedAfterNewObjectAssignment('LocalSend.apk', 0.5), 0.25);
    expect(download.file!.name, 'LocalSend.apk');
    expect(download.progress, 0.75);
  });

  test('keeps the number of attempts and the delay it is created with', () {
    expect(intsPassedToConstructor(), [3, 250]);
  });

  test('gives the power of 10 below a number', () {
    expect(topLevelFinalDouble(53317.0), 4);
  });

  test('late final variables in both branches of a condition', () {
    expect(shadesOfTheme(true), ['black', 'grey']);
    expect(shadesOfTheme(false), ['white', 'silver']);
  });

  test('late final variable read only when a field is null', () {
    buildCustomShades('blue');
    expect(builtShadeCount, 0);
    buildCustomShades(null);
    expect(builtShadeCount, 1);
  });

  test('remembers the flavor of the environment', () {
    AppConfig.setEnvironment('dark');
    expect(staticFieldRead(), Flavor.production);
  });

  test('the app keeps its own name in production', () {
    expect(staticFinalSingleton().callOfMethodThatOnlyReturnsTrue('LocalSend'), 'LocalSend');
  });

  test('counts launches', () {
    final launchesBefore = staticFieldPostIncrement();
    expect(staticFieldPostIncrement() - launchesBefore, 1);
    expect(staticFieldIncrement() - launchesBefore, 3);
  });

  test('tells whether time runs at another speed', () {
    expect(timeIsDilated(), false);
    setTimeDilation(5.0);
    expect(timeIsDilated(), true);
  });

  test('moves an installation to its second step and saves where its file is', () {
    final file = ReceivedFile('LocalSend.apk', null, 'Pixel', null);
    final installation = Installation('LocalSend', null, file);
    fieldsAssignedAroundCall(installation, '/Music');
    expect(installation.step, 2);
    expect(file.path, '/Music');
  });

  test('remembers the state that is set after creation', () {
    expect(privateLateFieldOfOtherLibrary(lateFieldOfNewObjectAssignedAfterCall('dark')), 'dark');
  });

  test('an installation gets its file after it is shown', () {
    final file = ReceivedFile('LocalSend.apk', null, 'Pixel', null);
    final installation = fieldAssignedAfterCallOnNewObject('LocalSend', file);
    expect(installation.app, 'LocalSend');
    expect(installation.step, 1);
    expect(installation.file, file);
  });

  test('an installation only gets a file that is saved somewhere', () {
    final file = ReceivedFile('LocalSend.apk', null, 'Pixel', '/Music');
    expect(fieldOfNewObjectAssignedOnOnePath('LocalSend', file).file, file);
    expect(fieldOfNewObjectAssignedOnOnePath('LocalSend', ReceivedFile('LocalSend.apk', null, 'Pixel', null)).file, null);
  });

  test('the progress of a transfer starts at zero and can be set back to zero', () {
    final transfer = createWithZeroInFieldOfUnknownType();
    expect(addToProgress(transfer, 0.25), 0.25);
    expect(addToProgress(transfer, 0.5), 0.75);
    assignZeroToFieldOfUnknownType(transfer);
    expect(addToProgress(transfer, 0.25), 0.25);
  });

  test('the margin is 2% of the width of the screen', () {
    setScreenWidth(360.0);
    expect(marginOfScreen(), 7.2);
  });

  test('assignment to static fields', () {
    expect(staticFieldAssignment('dark'), 'dark en');
  });

  test('++ on a top-level variable', () {
    final before = topLevelVariableIncrement();
    expect(topLevelVariableIncrement() - before, 1);
  });
}
