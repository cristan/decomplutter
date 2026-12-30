import 'package:test/test.dart';
import 'package:testapp/features/functions.dart';
import 'package:testapp/features/objects.dart';

import 'never_constant.dart';

void main() {
  test('joins the name and version, without the platform', () {
    expect(unusedNamed(first: 'LocalSend', second: '1.18.1', unused: 'android'), 'LocalSend-1.18.1');
  });

  test('gives the first item of a list, also when asked through another function', () {
    expect(typeArgumentPassedOn<String>(['LocalSend', 'Aves']), 'LocalSend');
  });

  test('gives the first map of a list when asked through another function', () {
    expect(typeArgumentInMapTypePassedOn<int>([{'LocalSend': 53317}, {'https': 443}]), {'LocalSend': 53317});
  });

  test('keeps only the items of the asked type', () {
    expect(typeArgumentWithBoundPassedOn<String>(['LocalSend', 53317, null]), ['LocalSend']);
  });

  test('shows the age and city only when details are asked, and otherwise the age 30', () {
    expect(callWithNamedParameters('LocalSend', 'Utrecht', true), 'LocalSend, 40, Utrecht');
    expect(callWithNamedParameters('LocalSend', 'Utrecht', false), 'LocalSend, 30, null');
  });

  test('named arguments that the compiler made positional', () {
    expect(namedArgumentsThatEveryCallPasses('LocalSend-1.18.1'), 'LOCALSEND-<1>.<18>.<1>');
  });

  test('asks for a path, with the fingerprint only when registered', () {
    expect(callWithNamedParameterPassedOn('/api/localsend/v2/info', 'A1B2C3', true),
        'GET /api/localsend/v2/info?fingerprint=A1B2C3');
    expect(callWithNamedParameterPassedOn('/api/localsend/v2/info', 'A1B2C3', false),
        'GET /api/localsend/v2/info');
  });

  test('describes a received file with its path, and a received message without one', () {
    expect(callWithEightArguments('1', 'logo-32.png', '/storage/emulated/0/Download/logo-32.png', 599, 'Nice Orange', false),
        '1 logo-32.png image /storage/emulated/0/Download/logo-32.png true false 599 Nice Orange');
    expect(callWithEightArguments('1', 'logo-32.png', '/storage/emulated/0/Download/logo-32.png', 599, 'Nice Orange', true),
        '1 logo-32.png text null false true 599 Nice Orange');
  });

  test('shows the volume of a channel, with null for the device unless details are asked', () {
    expect(callWithDoubleAndNamedArgument(VolumeMeter(), 'left', -6.5, 'headphones', true), 'left -6.5 headphones');
    expect(callWithDoubleAndNamedArgument(VolumeMeter(), 'right', -3.25, 'headphones', false), 'right -3.25 null');
  });

  test('shows the volume of a channel in dB unless another unit is given', () {
    expect(callWithDoubleAndOptionalPositional(VolumeMeter(), 'left', -6.5, 'LUFS', true), 'left -6.5 LUFS');
    expect(callWithDoubleAndOptionalPositional(VolumeMeter(), 'right', -3.25, 'LUFS', false), 'right -3.25 dB');
  });

  test('describes an app with its version when another describer does the work', () {
    expect(callOfOverridePassingArgumentsOn(DescriberPassingOn(DescriberUsingAll()), 'LocalSend', '1.18.1'), 'LocalSend-1.18.1');
  });

  test('describes only the name, also when the version is given', () {
    expect(callOfOverrideIgnoringNamedParameter(DescriberUsingLast(), 'LocalSend', '1.18.1', true), 'LocalSend...');
    expect(callOfOverrideIgnoringNamedParameter(DescriberUsingLast(), 'Aves', '1.15.14', false), 'Aves...');
  });

  test('describes only the name when the version is left out', () {
    expect(callOmittingIgnoredParameter(BriefDescriber(), 'LocalSend'), 'only LocalSend');
  });

  test('lists the first 36 chemical symbols, with the given one for nitrogen', () {
    expect(manyNamedParameters(nitrogen: 'Az'),
        'H He Li Be B C Az O F Ne Na Mg Al Si P S Cl Ar K Ca Sc Ti V Cr Mn Fe Co Ni Cu Zn Ga Ge As Se Br Kr');
  });

  test('doubles a number and the next one, and adds the results', () {
    expect(localFunction(443), 1774);
  });

  test('lists two port numbers from low to high', () {
    expect(cascade(53317, 443), [443, 53317]);
  });

  test('writes "files" after the number', () {
    expect(functionCallWithNamedArgument((count, {other}) => '$count $other', 443), '443 files');
  });

  test('says "Good day" only when it has to be formal', () {
    expect(callWithOptionalPositional('LocalSend', false), 'Hello, LocalSend');
    expect(callWithOptionalPositional('LocalSend', true), 'Good day, LocalSend');
  });

  test('adds the advice to an error when there is any', () {
    expect(errorWithAdvice('Port 53317 is in use', 'Close LocalSend'), 'Port 53317 is in use: Close LocalSend');
    expect(errorWithAdvice('Port 53317 is in use'), 'Port 53317 is in use');
  });

  test('adds the cause to an error when it is known', () {
    final describe = neverConstant(errorWithCause);
    expect(describe('LocalSend cannot start', StateError('Port 53317 is in use')), 'LocalSend cannot start: Port 53317 is in use');
    expect(describe('LocalSend cannot start'), 'LocalSend cannot start');
  });

  test('tells an unchanged alias from a new one and a removed one', () {
    expect(isUnchanged(unchanged), true);
    expect(isUnchanged('LocalSend'), false);
    expect(isUnchanged(null), false);
  });

  test('calls someone without a name anonymous', () {
    expect(arrowFunction(''), 'anonymous');
    expect(arrowFunction('LocalSend'), 'LocalSend');
  });

  test('gives the app at a position', () {
    expect(callWithCastInt(['LocalSend', 'Aves'], 1), 'Aves');
  });

  test('keeps each name once', () {
    expect(tearOffOfVoidArrowFunction(['LocalSend', 'LocalSend']), {'LocalSend'});
  });

  test('adds up the delays', () {
    expect(tearOffOfVoidArrowFunctionWithDouble([0.5, 0.75]), 1.25);
  });

  test('double parameter without field_8', () {
    expect(doubleParameterOfInlinedTearOff([0.5, 0.75]), [0.25, 0.375]);
  });

  test('double argument that depends on a condition', () {
    expect(conditionalDoubleAsArgument(neverConstant(true), 0.5), 'volume -0.5');
    expect(conditionalDoubleAsArgument(neverConstant(false), 0.5), 'volume 0.5');
  });

  test('default values of positional parameters', () {
    expect(positionalDefaults('Aves'), 'Aves, 2, 5');
    expect(positionalDefaults('Aves', 3), 'Aves, 3, 5');
  });

  test('private method of another library', () {
    expect(privateMethodOfOtherLibrary(neverConstant(true)), 2);
  });

  test('private function of another library', () {
    expect(privateFunctionOfOtherLibrary('LocalSend', 'Settings'), 'LocalSend - Settings');
  });

  test('tear-off of a private function of another library', () {
    expect(tearOffOfPrivateFunctionOfOtherLibrary(), true);
  });
}
