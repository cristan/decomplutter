import 'package:test/test.dart';
import 'package:testapp/features/async.dart';
import 'package:testapp/features/classes.dart';
import 'package:testapp/features/closures.dart';

import 'never_constant.dart';

void main() {
  test('builds the address for an upload', () {
    expect(closureInStaticField('https', '0.0.0.0'), 'https://0.0.0.0:8080/api/localsend/v2/prepare-upload');
  });

  test('passes the scheme, host and port in the right order', () {
    expect(untypedFunctionCall((String scheme, String host, {required int port}) => '$scheme://$host:$port'), 'https://0.0.0.0:8080');
  });

  test('named parameter after a parameter that the closure never reads', () {
    expect(closurePassingOnNamedParameter()(443, 0.5), 'at 443');
    expect(closurePassingOnNamedParameter()(443, 0.5, labelText: neverConstant('LocalSend')), 'LocalSend');
  });

  test('captured double parameter without field_8', () {
    expect(closureCapturingDoubleParameterOfClosure()(0.5)(-0.5), -0.25);
  });

  test('remembers the number to multiply by', () {
    expect(closureCapturingDouble(0.5)(-0.5), -0.25);
    expect(closureCapturingDouble(-1e300)(1e300), double.negativeInfinity);
  });

  test('reads the numbers of an IP address one after the other', () {
    final nextNumber = neverConstant<dynamic Function()>(closureChangingCapturedIntInLoop(46, '224.0.0.167'));
    expect([nextNumber(), nextNumber(), nextNumber(), nextNumber()], ['224', '0', '0', '167']);
  });

  test('gives the IP address from before the change', () {
    expect(fieldOfCapturedObjectReadBeforeChange(HttpAddress('224.0.0.167', 53317)), '224.0.0.167');
  });

  test('gives the current IP address', () {
    expect(capturedVariableReadBeforeAnotherIsSet('0.0.0.0', '224.0.0.167'), '224.0.0.167');
  });

  test('recognizes the theme it was asked to look for', () {
    final isDark = neverConstant(closureCapturingInlinedParameter('dark'));
    expect(isDark('dark'), true);
    expect(isDark('light'), false);
    final isDarkMode = neverConstant(closureCapturingInlinedText('dark'));
    expect(isDarkMode('dark mode'), true);
    expect(isDarkMode('dark'), false);
  });

  test('recognizes each of two themes it was asked to look for', () {
    final themeChecks = closuresCapturingInlinedParameters('dark', 'light');
    final isDark = neverConstant(themeChecks.first);
    final isLight = neverConstant(themeChecks.last);
    expect(isDark('dark'), true);
    expect(isDark('light'), false);
    expect(isLight('light'), true);
    expect(isLight('dark'), false);
  });

  test('closure of an inlined function that has its own code', () {
    final isGerman = neverConstant(closureOfInlinedFunctionWithItsOwnCode('de'));
    expect([isGerman('de'), isGerman('fi')], [true, false]);
  });

  test('closure of an inlined method of another object', () {
    final isFinnish = neverConstant(Language('de').closureOfInlinedMethodOfAnotherObject(Language('fi')));
    expect([isFinnish('de'), isFinnish('fi')], [false, true]);
  });

  test('recognizes every theme but the given one when asked to', () {
    final isDark = neverConstant(localFunctionsWithTheSameName('dark', false));
    final isNotDark = neverConstant(localFunctionsWithTheSameName('dark', true));
    expect(isDark('dark'), true);
    expect(isDark('light'), false);
    expect(isNotDark('dark'), false);
    expect(isNotDark('light'), true);
  });

  test('gives the chosen theme, and the dark one when none is chosen', () {
    final themeOrDark = neverConstant(genericClosureCapturingParameter<String>('dark'));
    expect(themeOrDark('light'), 'light');
    expect(themeOrDark(null), 'dark');
  });

  test('gives only the name of a file when no folder is set', () {
    final pathOf = neverConstant<dynamic Function(String)>(closureCapturingOptionThatNobodySets());
    expect(pathOf('a.txt'), 'a.txt');
  });

  test('remembers an object of a class called Context', () {
    expect(closureCapturingObjectOfClassContext('dark')(), 'dark');
  });

  test('changes the name of a theme to the given name', () {
    final theme = ThemeDescription();
    closureSettingField(theme)('light');
    expect(theme.name, 'light');
  });

  test('tells how far a counter is behind the largest one', () {
    final files = Counter()..count = 443;
    final bytes = Counter()..count = 53317;
    expect(files.distanceToLargest(bytes)(), 52874);
    expect(bytes.distanceToLargest(files)(), 0);
  });

  test('passes on the new name of a theme, unless nobody asked for it', () {
    final theme = ThemeDescription();
    closureCallingOptionalCallback(closureSettingField(theme))('light');
    expect(theme.name, 'light');
    closureCallingOptionalCallback(null)('dark');
    expect(theme.name, 'light');
  });

  test('makes a function for whole numbers when asked for one', () {
    expect(closurePassingOnTypeArgument<int>(genericClosure)(), isA<int Function(int)>());
  });

  test('reads a setting with the function that belongs to it', () {
    expect(tearOffInConstObject(Settings()), 'theme: dark');
  });

  test('a method that is passed on without calling it still looks up settings', () {
    final valueOf = neverConstant(instanceTearOff());
    expect(valueOf('theme'), 'dark');
    expect(valueOf('language'), null);
  });

  test('constructor tear-off', () {
    expect(neverConstant(constructorTearOff)()().valueOf('theme'), 'dark');
  });

  test('closure that returns a closure', () {
    expect(closureReturningClosure()(3)(443), 1329);
  });

  test('async closure', () async {
    expect(await asyncClosure()(443), 886);
  });

  test('local function that a catch block calls', () async {
    final sent = <String>[];
    await localFunctionCalledInCatch(sent.add, fetchNumber(443));
    await localFunctionCalledInCatch(sent.add, returnFromAwaitFor(Stream.fromFutures([fetchNumber(443)]), 1024));
    expect(sent, ['886 bytes', 'Failed: Bad state: No number above 1024']);
  });
}
