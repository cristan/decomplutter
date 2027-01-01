import 'package:test/test.dart';
import 'package:testapp/features/classes.dart';
import 'package:testapp/features/objects.dart';
import 'package:testapp/features/type_system.dart';

import 'never_constant.dart';

void main() {
  test('describes a dog as an animal and a good dog', () {
    expect(superCall('Aves'), 'An animal called Aves, a good dog');
  });

  test('gives half of a whole number, with its decimals', () {
    expect([smallIntToDouble(Dog('Aves', goodBoy: true)), smallIntToDouble(Dog('Aves', goodBoy: false))], [4.5, 2.5]);
  });

  test('tells two points at the same place from two at different places', () {
    expect(hashCodesOfTwoObjects(Point(443, 53317), Point(443, 53317)), true);
    expect(hashCodesOfTwoObjects(Point(443, 53317), Point(53317, 443)), false);
  });

  test('reading the token signs in, even when nothing uses it', () {
    expect(lateFieldWithUnusedValue(), 'signed in');
  });

  test('gives addresses with the same IP the same number only when their ports match', () {
    expect(objectHashCode(HttpAddress('0.0.0.0', 53317)) == objectHashCode(HttpsAddress('0.0.0.0', 53317)), true);
    expect(objectHashCode(HttpAddress('0.0.0.0', 53317)) == objectHashCode(HttpAddress('0.0.0.0', 443)), false);
  });

  test('a peer has the number of its address', () {
    expect(Peer(HttpAddress('0.0.0.0', 53317)).addressNumber == objectHashCode(HttpAddress('0.0.0.0', 53317)), true);
  });

  test('gives an HTTP status its code as its number', () {
    expect(objectHashCode(HttpStatus(403)), 403);
  });

  test('gives the old name of a theme only when the theme gets another name', () {
    final dark = ThemeDescription()..name = 'dark';
    expect([replacedName(dark, neverConstant(true)), dark.name], ['dark', 'light']);
    final blue = ThemeDescription()..name = 'blue';
    expect([replacedName(blue, neverConstant(false)), blue.name], [null, 'blue']);
  });

  test('says none for a theme that keeps its name', () {
    expect(replacedNameOrNone(ThemeDescription()..name = 'dark', neverConstant(true)), 'dark');
    expect(replacedNameOrNone(ThemeDescription()..name = 'dark', neverConstant(false)), 'none');
  });

  test('an upload can get its folder after it is created', () {
    expect(lateFieldLeftUnsetByConstructor('Download', 'photo.jpg'), 'Download/photo.jpg');
  });

  test('field of a late field, read before a condition', () {
    expect(() => fieldOfLateFieldReadBeforeCondition(Upload('photo.jpg'), neverConstant(false)), throwsA(isA<Error>()));
    expect(fieldOfLateFieldReadBeforeCondition(Upload('photo.jpg')..saveIn('Download'), neverConstant(true)), 8);
  });

  test('uses the folder of the upload when no other folder is given', () {
    final upload = Upload('photo.jpg')..saveIn('Download');
    expect(lateFieldAsFallback(neverConstant('Pictures'), upload), 'Pictures');
    expect(lateFieldAsFallback(null, upload), 'Download');
  });

  test('a download only has a folder when it is given one', () {
    expect(lateFieldSetOnOnePathOfConstructor(neverConstant('Download')).folder, 'Download');
    expect(() => lateFieldSetOnOnePathOfConstructor(neverConstant(null)).folder, throwsA(isA<Error>()));
  });

  test('writes the assignment of a late final field, instead of the check that it is not set yet', () {
    final upload = Upload('photo.jpg');
    expect(lateFinalFieldAssignment(upload, 'Laptop'), 'Laptop');
    expect(() => lateFinalFieldAssignment(upload, 'Phone'), throwsA(isA<Error>()));
  });

  test('shows the tray icon and opens the window', () {
    final trayIcon = TrayIcon();
    final window = AppWindow();
    callsOfMethodsWithEqualCode(Desktop()
      ..trayIcon = trayIcon
      ..window = window);
    expect([trayIcon.isShown, window.isOpen], [true, true]);
  });

  test('fields of late fields as the values of a conditional expression', () {
    final desktop = Desktop()
      ..trayIcon = TrayIcon()
      ..window = createOpenWindow();
    expect([fieldOfLateFieldOnEachPath(desktop, neverConstant(true)), fieldOfLateFieldOnEachPath(desktop, neverConstant(false))], [false, true]);
  });

  test('creates a shown tray icon and an open window', () {
    expect([createShownTrayIcon().isShown, createOpenWindow().isOpen], [true, true]);
  });

  test('turns off the microphones of a video call', () {
    final call = VideoCall();
    expect([call.microphone.gain, call.spareMicrophone.gain], [75, 75]);
    call.turnOffMicrophones();
    expect([call.microphone.gain, call.spareMicrophone.gain], [0, 0]);
  });

  test('a room has the fan and the lamp it was made with', () {
    final room = createRoom(Fan(), Lamp());
    expect([room.fan.speed, room.lamp.brightness], [1, 2]);
  });

  test('accepts a text but not a number as the label of a shared item', () {
    final call = VideoCall()..sharedItem = Labeled('DCIM');
    expect([call.isLabelOfSharedItem('Music'), call.isLabelOfSharedItem(599)], [true, false]);
  });

  test('writes a getter in every class that has it, also when the compiler merged its code with that of another getter', () {
    expect(gettersWithEqualCode(GermanTranslations()), 'Online, Name, Name');
    expect(gettersWithEqualCode(DutchTranslations()), 'Online, Naam, Apparaatnaam');
    expect(gettersWithEqualCode(FrenchTranslations()), 'En ligne, Nom, Alias');
  });

  test('writes a toString that overrides that of Iterable, also when the compiler merged it with an equal one of another class', () {
    expect(overridesWithEqualCode(SelectedFiles(neverConstant(['DCIM', 'Music']))), 'DCIM, Music');
    expect(overridesWithEqualCode(ReceivedFiles(neverConstant(['DCIM', 'Music']))), 'DCIM, Music');
  });

  test('writes a call of a getter by its name when the compiler merged its override with a getter of another class', () {
    expect(NetworkStatus(neverConstant('LocalSend')).callOfGetterWithEqualOverride(), 'Status: Connected to LocalSend');
    expect(OfflineStatus().callOfGetterWithEqualOverride(), 'Status: Not connected');
    expect(Notice().callOfGetterWithEqualOverride(), 'Notice: Update available');
    expect(OfflineNotice().callOfGetterWithEqualOverride(), 'Notice: Not connected');
  });

  test('gives back the temperature in Fahrenheit that it was set to', () {
    expect(instanceSetter(212.0), 212.0);
  });

  test('a new temperature is 0.0 degrees Celsius', () {
    expect(createWithZeroDouble(), 'Celsius: 0.0');
  });

  test('a car with seven seats has four wheels', () {
    final car = subclassOfClassWithFactory(7);
    expect([car.seats, car.wheels], [7, 4]);
  });

  test('a theme without a sentence gets its name instead', () {
    final light = objectWithDefaultInField('light', null);
    expect([light.name, light.sentence], ['light', 'light']);
    expect(objectWithDefaultInField('light', 'The theme is light').sentence, 'The theme is light');
  });

  test('a stack trace line that names no code is shown as unparsed', () {
    expect(fieldsWithFixedValues(neverConstant('<asynchronous suspension>')), '<asynchronous suspension> (unparsed)');
  });

  test('a new order has no items left to pack', () {
    expect(fieldSetByParameterAndAgain(3), 0);
  });

  test('a new window has no old title', () {
    expect(fieldSetAfterClosureReadsIt('Settings'), [null, 'Settings']);
  });

  test('operator + of a class', () {
    expect(binaryOperator(Point(443, 1), Point(53317, 3)).toString(), 'Point(53760, 4)');
  });

  test('super parameters', () {
    expect(superParameters('Aves', neverConstant(false)).describe(), 'An animal called Aves, a naughty dog');
  });

  test('writes the name of a field read from an object that can be null', () {
    expect(fieldOfObjectOrNull(neverConstant(true), '<asynchronous suspension>'), '<asynchronous suspension>');
    expect(fieldOfObjectOrNull(neverConstant(false), '<asynchronous suspension>'), null);
  });

  test('factory constructor', () {
    expect([factoryOfSuperclass('bicycle').wheels, factoryOfSuperclass('car').wheels], [2, 4]);
  });

  test('call after a type test against several classes', () {
    final address = HttpAddress('0.0.0.0', 53317);
    expect(address.callAfterTypeTest(StackTrace.current, 'api/localsend/v2/info'), 'http://0.0.0.0:53317/api/localsend/v2/info');
    expect(address.callAfterTypeTest(neverConstant<Object>(StateError('No element')), 'api/localsend/v2/info'), 'no stack trace');
  });

  test('call of a static setter', () {
    final notifier = ScanNotifier()..isScanning = true;
    staticSetter(notifier);
    expect(ScanNotifier.active?.scanCount, 1);
  });

  test('initializers for non-nullable fields in a named constructor', () {
    expect(intervalLength(3, 7), 12);
  });

  test('initializer list', () {
    final point = initializerList([443, 53317]);
    expect([point.x, point.y], [443, 53317]);
  });

  test('final field that the constructor body reads', () {
    final image = finalFieldReadInConstructorBody(5, 4, 4);
    expect([image.rowStride, image.byteCount], [3, 12]);
  });

  test('super constructor call', () {
    expect(superConstructorCall('IMG_20180606').file, 'IMG_20180606.png');
  });

  test('creates an object whose inlined constructor calls the super constructor', () {
    expect(superConstructorCallOfInlinedConstructor(20180606).file, 'IMG_20180606.jpg');
    expect(namedSuperConstructorCallOfInlinedConstructor(20180606).file, 'scan_20180606.png');
  });

  test('passes a field to the constructor of an SDK superclass', () {
    expect(superConstructorOfSdkClass('IMG_20180606.jpg').message, 'IMG_20180606.jpg');
  });

  test('leaves out a super constructor call that creating the object implies', () {
    final mapper = implicitSuperConstructorCall('FileInfo');
    expect(mapper.id, 'FileInfo');
    expect(mapper.subtypes.length, 0);
    expect(implicitSuperConstructorCallInTry('FileInfo')?.id, 'FileInfo');
  });

  test('leaves out a super constructor call that a constructor implies', () {
    expect(implicitSuperConstructorCallInConstructor('FileInfo').id, 'FileInfo');
  });

  test('writes the name of a method called on an object of one of two classes', () {
    expect(callOnEitherObject(neverConstant(true), '0.0.0.0', 53317), 'https://0.0.0.0:53317');
    expect(callOnEitherObject(neverConstant(false), '0.0.0.0', 53317), 'http://0.0.0.0:53317');
  });

  test('`^` in a getter that the compiler merged with another', () {
    final hashCode = objectHashCode(FileNames('logo-32.png', 'image/png'));
    expect(hashCode == objectHashCode(CertificatePair('logo-32.png', 'image/png')), true);
    expect(hashCode == objectHashCode(FileNames('logo-32.png', 'LocalSend')), false);
  });

  test('even int passed to a method with two implementations', () {
    expect(callWithEvenInt(HttpAddress('0.0.0.0', 53317)), 'http://0.0.0.0:8080');
    expect(callWithEvenInt(HttpsAddress('0.0.0.0', 53317)), 'https://0.0.0.0:8080');
  });

  test('hashCode of an enum', () {
    expect(shareHash('LocalSend', ShareMethod.link) ^ 'LocalSend'.hashCode, identityHashCode(ShareMethod.link));
  });
}
