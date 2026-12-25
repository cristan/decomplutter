import 'package:test/test.dart';
import 'package:testapp/features/classes.dart';
import 'package:testapp/features/closures.dart';

import 'hidden_from_compiler.dart';

void main() {
  test('builds the address for an upload', () {
    expect(closureInStaticField('https', '0.0.0.0'), 'https://0.0.0.0:8080/api/localsend/v2/prepare-upload');
  });

  test('passes the scheme, host and port in the right order', () {
    expect(untypedFunctionCall((String scheme, String host, {required int port}) => '$scheme://$host:$port'), 'https://0.0.0.0:8080');
  });

  test('remembers the number to multiply by', () {
    expect(closureCapturingDouble(0.5)(-0.5), -0.25);
    expect(closureCapturingDouble(-1e300)(1e300), double.negativeInfinity);
  });

  test('gives the chosen theme, and the dark one when none is chosen', () {
    final themeOrDark = hiddenFromCompiler(genericClosureCapturingParameter<String>('dark'));
    expect(themeOrDark('light'), 'light');
    expect(themeOrDark(null), 'dark');
  });

  test('changes the name of a theme to the given name', () {
    final theme = ThemeDescription();
    closureSettingField(theme)('light');
    expect(theme.name, 'light');
  });

  test('makes a function for whole numbers when asked for one', () {
    expect(closurePassingOnTypeArgument<int>(genericClosure)(), isA<int Function(int)>());
  });

  test('a method that is passed on without calling it still looks up settings', () {
    final valueOf = hiddenFromCompiler(instanceTearOff());
    expect(valueOf('theme'), 'dark');
    expect(valueOf('language'), null);
  });
}
