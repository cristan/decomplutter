import 'dart:async';
import 'dart:io';

import 'package:test/test.dart';
import 'package:testapp/features/legacy.dart';
import 'package:testapp/features/type_system.dart';

import 'never_constant.dart';

void main() {
  test('a legacy subclass of a base class compiles in Dart 3', () {
    expect(entryType(), Entry);
  });

  test('a box with a whole number gives that number, or a list with it, after a delay', () async {
    final box = Box<int>(443);
    const delay = Duration(milliseconds: 10);
    expect(box.valueAfter(delay), isA<Future<int>>());
    expect(box.listAfter(delay), isA<Future<List<int>>>());
    expect(await box.valueAfter(delay), 443);
    expect(await box.listAfter(delay), [443]);
  });

  test('tells an error of a web request from other errors', () {
    expect(isHttpError(const HttpException('404')), true);
    expect(isHttpError(const FormatException('404')), false);
    expect(isHttpError(null), false);
  });

  test('tells an exception from an error', () {
    expect(isCheckOfException(const HttpException('404')), true);
    expect(isCheckOfException(StateError('No element')), false);
    expect(isCheckOfException(null), false);
  });

  test('counts null as a nullable exception, but not an error', () {
    expect(isCheckOfNullableException(const HttpException('404')), true);
    expect(isCheckOfNullableException(StateError('No element')), false);
    expect(isCheckOfNullableException(null), true);
  });

  test('tells an error from an exception', () {
    expect(isCheckOfError(StateError('No element')), true);
    expect(isCheckOfError(AsyncError('No element', StackTrace.current)), true);
    expect(isCheckOfError(const HttpException('404')), false);
    expect(isCheckOfError(null), false);
  });

  test('counts null as a nullable error, but not an exception', () {
    expect(isCheckOfNullableError(StateError('No element')), true);
    expect(isCheckOfNullableError(AsyncError('No element', StackTrace.current)), true);
    expect(isCheckOfNullableError(const HttpException('404')), false);
    expect(isCheckOfNullableError(null), true);
  });

  test('reports success or failure with its message', () {
    expect(sealedClassSwitch(Success('Finished')), 'Success: Finished');
    expect(sealedClassSwitch(Failure('The recipient has rejected the request.')), 'Failure: The recipient has rejected the request.');
  });

  test('field of a subclass', () {
    expect(Success('Finished').fieldOfSubclass(), 'Finished');
    expect(Failure('The recipient has rejected the request.').fieldOfSubclass(), 'Failure: The recipient has rejected the request.');
  });

  test('takes the first of a list, or the fallback when it is empty', () {
    expect(genericExtension([]), 'nobody');
    expect(genericExtension(['LocalSend']), 'LocalSend');
  });

  test('leaves out the missing names', () {
    expect(genericExtensionGetter(['LocalSend', null]), ['LocalSend']);
  });

  test('shows a side of zero as 0.0', () {
    expect(constantWithZeroDouble(false, 0.5), 'Side: 0.0');
    expect(constantWithZeroDouble(true, 0.5), 'Side: 0.5');
  });

  test('gives the perimeter of a square', () {
    expect(perimeterAfterCast(true, 0.5), 2.0);
  });

  test('keeps a bound on type arguments used as values', () {
    expect([boundedTypeParameterAsValue<int>(), boundedTypeParameterAsValue<double>()], [int, double]);
  });

  test('tells a text from a list', () {
    expect(isCheck('LocalSend'), true);
    expect(isCheck(['LocalSend']), false);
  });

  test('tells a list of texts from a list of numbers and from a text', () {
    expect(isCheckOfGeneric(['LocalSend']), true);
    expect(isCheckOfGeneric([599]), false);
    expect(isCheckOfGeneric('LocalSend'), false);
  });

  test('does not take a number for a list of numbers', () {
    expect(isCheckOfListOfInt(2), false);
  });

  test('tells whether a value has the type that is asked for', () {
    expect(isCheckOfTypeArgument<String>('LocalSend'), true);
    expect(isCheckOfTypeArgument<int>('LocalSend'), false);
  });

  test('writes the type parameter of a function where the function uses it as a value', () {
    expect([typeParameterAsValue<String>(), typeParameterAsValue<int>()], [String, int]);
  });

  test('leaves out the check that Dart itself does when it adds to a list', () {
    expect(addToListOfTypeArgument<String>('DCIM', 'Music'), ['DCIM', 'Music']);
    expect(() => addToListOfTypeArgument<int>('DCIM', 'Music'), throwsA(isA<TypeError>()));
  });

  test('writes the type parameter of a class where a method uses it as a value', () {
    expect(Labeled('DCIM').describeWithType(), 'Labeled<String>(DCIM)');
  });

  test('takes a text as a text label, now or in the future, but not a number', () {
    expect(Labeled('DCIM').isLabelOrFuture('Music'), true);
    expect(Labeled('DCIM').isLabelOrFuture((() async => 'Music')()), true);
    expect(Labeled('DCIM').isLabelOrFuture(599), false);
    expect(Labeled('DCIM').isLabelOrFuture((() async => 599)()), false);
  });

  test('keeps only the items that could be labels, or only the lists of them', () {
    expect(Labeled('DCIM').classTypeArgumentPassedOn(['Music', 599, ['Documents']]), ['Music']);
    expect(Labeled('DCIM').classTypeArgumentInListTypePassedOn(['Music', [599], ['Documents']]), [['Documents']]);
  });

  test('an item with a new text as its label accepts other texts as labels, but not a number', () {
    final music = Labeled('DCIM').withLabel('Music');
    expect(music.label, 'Music');
    expect(music.isLabelOrFuture('Documents'), true);
    expect(music.isLabelOrFuture(599), false);
  });

  test('an item with a list of labels accepts another list, but not a single label', () {
    final folders = Labeled('DCIM').withLabels(['Music', 'Documents']);
    expect(folders.label, ['Music', 'Documents']);
    expect(folders.isLabelOrFuture(['Pictures']), true);
    expect(folders.isLabelOrFuture('Pictures'), false);
  });

  test('gives the label when asked for it later', () {
    expect(neverConstant<Object? Function()>(Labeled('DCIM').closureReturningClassType())(), 'DCIM');
    expect(neverConstant(closureOfInlinedMethodOfGenericClass(Labeled('DCIM')))(), 'DCIM');
  });

  test('recognizes its own list of labels when asked later', () {
    final labels = ['Music', 'Documents'];
    final isLabels = neverConstant<Function>(LabeledList(labels).closureOfInlinedSuperclassMethod());
    expect(isLabels(labels), true);
    expect(isLabels(['Pictures']), false);
  });

  test('type arguments of a superclass in created objects', () {
    final copies = LabeledList(['Music', 'Documents']).twoCopiesByInlinedSuperclassMethod();
    expect(copies, [isA<Labeled<List<String>>>(), isA<Labeled<List<String>>>()]);
    expect((copies.first as Labeled).label, ['Music', 'Documents']);
  });

  test('type arguments of a superclass in a cast', () {
    final folders = LabeledList(['Music', 'Documents']);
    expect(folders.castByInlinedSuperclassMethod(['Pictures']), ['Pictures']);
    expect(() => folders.castByInlinedSuperclassMethod('Pictures'), throwsA(isA<TypeError>()));
  });

  test('casts to type arguments of another object', () {
    expect(castToTypeArgumentOfObject(Labeled<String>('DCIM'), neverConstant('Music')), 'Music');
    final reader = LabelReader(LabelPair('DCIM', 599).checkOfFirst());
    expect(castToFunctionTakingTypeArgumentOfObject(reader, 'DCIM'), true);
    expect(castToFunctionTakingTypeArgumentOfObject(reader, 'Music'), false);
  });

  test('recognizes the label in a pair of a label and a number when asked later', () {
    final isLabel = neverConstant<Function>(LabelPair('DCIM', 599).checkOfFirst().isLabel);
    expect(isLabel('DCIM'), true);
    expect(isLabel('Music'), false);
  });

  test('keeps only the texts among the items when asked later', () {
    expect(neverConstant(tearOffInGenericClass(Labeled<String>('DCIM')))(['Music', 599, ['Documents']]), ['Music']);
  });

  test('copies the label', () {
    expect(copyWithTypeArgumentOfObject(Labeled('DCIM')).label, 'DCIM');
    expect(copyWithNullableTypeArgumentOfObject(Labeled('DCIM')).label, 'DCIM');
  });

  test('makes a list with two empty places, in which a text fits', () {
    expect(listWithTypeArgumentOfObject(Labeled('DCIM'))..[0] = 'Music', ['Music', null]);
  });

  test('has a different icon for each kind of file', () {
    expect([shortMethodsOfSubclasses(neverConstant(Medium())), shortMethodsOfSubclasses(neverConstant(Photo())), shortMethodsOfSubclasses(neverConstant(Panorama()))], ['file', 'image', 'wide image']);
  });

  test('tells whether a label has more than five letters', () {
    expect([readOfGenericField(Labeled('DCIM')), readOfGenericField(Labeled('Music')), readOfGenericField(Labeled('Documents'))], [false, false, true]);
  });

  test('shows the size of a file in kilobytes', () {
    expect(extensionGetterOnInt(599), '0.6 KB');
    expect(extensionGetterOnInt(443), '0.4 KB');
    expect(extensionGetterOnInt(44620095), '44620.1 KB');
  });

  test('getter of an extension on double', () {
    expect(extensionGetterOnDouble(1609.344), '1.6 km');
  });

  test('getter of an extension that ignores its receiver', () {
    storageFolder = neverConstant('Download');
    expect(extensionGetterIgnoringReceiver(), 'Download');
  });

  test('static field of an extension', () {
    expect(staticFieldOfExtension(neverConstant('LocalSend')), ['LocalSend']);
    expect(staticFieldOfExtension(neverConstant('testapp')), ['LocalSend', 'testapp']);
  });

  test('adds a missing method to an interface', () {
    expect(interfaceMethodWithOneImplementation(neverConstant('theme'))(SavedPreferences({'theme': 'dark'})), 'dark');
    expect(interfaceMethodWithOneImplementation(neverConstant('color'))(SavedPreferences({'theme': 'dark'})), 'default');
  });

  test('abstract method with an extra optional parameter in one override', () {
    expect(abstractMethodWithDifferentOverrides('Pixel 8')(ActiveTransfer(20)), '20 files for Pixel 8');
    expect(abstractMethodWithDifferentOverrides('Pixel 8')(BatchTransfer(20)), '20 files for Pixel 8, 10 at a time');
  });

  test('field that a mixin reads from its class', () {
    expect(mixinMethod('LocalSend'), 'Hello, LocalSend');
  });

  test('puts the scheme of a web address before another address', () {
    expect(getterOfSdkInterface('://localsend.org')(Uri.parse('https://github.com/localsend/localsend')), 'https://localsend.org');
  });

  test('type check with is', () {
    expect(isCheckOfClass(Circle(0.5)), true);
    expect(isCheckOfClass(Square(0.5)), false);
  });

  test('cast with as', () {
    expect(asCastOfClass(Square(0.5)).side, 0.5);
    expect(() => asCastOfClass(Circle(0.5)), throwsA(isA<TypeError>()));
  });

  test('inherited method', () {
    expect(inheritedMethodCall(0.5), 'A shape with area 0.25');
  });

  test('method calls that may pass what a register still held', () {
    expect([ActiveTransfer(20), BatchTransfer(20)].join(', '), '19 files left, 10 files left, 10 at a time');
  });

  test('method call on the result of a method call', () {
    expect(methodCallOnResult(0.5), 'A SHAPE WITH AREA 0.25');
  });

  test('mixin of two classes', () {
    expect(mixinOfTwoClasses(neverConstant('/chats')), ['# Page /chats', '# Page /chats']);
  });
}
