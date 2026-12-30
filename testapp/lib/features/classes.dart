import 'fields.dart';
import 'objects.dart';
import 'support.dart';
import 'type_system.dart';

class Point {
  final int x;
  final int y;

  const Point(this.x, this.y);

  const Point.origin() : this(0, 0);

  Point.fromList(List<int> coordinates)
      : x = coordinates[0],
        y = coordinates[1];

  factory Point.parse(String text) {
    final parts = text.split(',');
    return Point(int.parse(parts[0]), int.parse(parts[1]));
  }

  @neverInline
  int get manhattanDistance => x.abs() + y.abs();

  @neverInline
  Point operator +(Point other) => Point(x + other.x, y + other.y);

  @neverInline
  Point operator -() => Point(-x, -y);

  @override
  @neverInline
  bool operator ==(Object other) => other is Point && other.x == x && other.y == y;

  @override
  @neverInline
  int get hashCode => Object.hash(x, y);

  @override
  @neverInline
  String toString() => 'Point($x, $y)';
}

@neverInline
Point generativeConstructor(int x, int y) => Point(x, y);

@neverInline
Point constConstructor() => const Point(1, 2);

@neverInline
Point redirectingConstructor() => const Point.origin();

@neverInline
Point initializerList(List<int> coordinates) => Point.fromList(coordinates);

@neverInline
Point factoryConstructor(String text) => Point.parse(text);

@neverInline
int fieldRead(Point point) => point.x + point.y;

@neverInline
int instanceGetter(Point point) => point.manhattanDistance;

@neverInline
Point binaryOperator(Point a, Point b) => a + b;

@neverInline
Point unaryOperator(Point point) => -point;

@neverInline
bool equalityOperator(Point a, Point b) => a == b;

@neverInline
int hashCodeOverride(Point point) => point.hashCode;

@neverInline
bool hashCodesOfTwoObjects(Point a, Point b) => a.hashCode == b.hashCode;

@neverInline
String toStringOverride(Point point) => point.toString();

abstract class DeviceAddress {
  final String ip;
  final int port;

  DeviceAddress(this.ip, this.port);

  @override
  bool operator ==(Object other) => other is DeviceAddress && other.ip == ip && other.port == port;

  @override
  int get hashCode => Object.hash(ip, port);

  String url(String sessionId, String fileId, String app, String version, String action, String token);

  String urlOnPort(int otherPort);

  String urlOfPath(String path);

  @neverInline
  String callAfterTypeTest(Object details, String path) => details is StackTrace ? urlOfPath(path) : 'no stack trace';

  String downloadUrl(String sessionId, String fileId, String app, String version, String action, String pin);
}

class HttpAddress extends DeviceAddress {
  HttpAddress(super.ip, super.port);

  @override
  @neverInline
  String url(String sessionId, String fileId, String app, String version, String action, String token) =>
      'http://$ip:$port/api/$app/$version/$action?sessionId=$sessionId&fileId=$fileId&token=$token';

  @override
  @neverInline
  String urlOnPort(int otherPort) => 'http://$ip:$otherPort';

  @override
  @neverInline
  String urlOfPath(String path) => 'http://$ip:$port/$path';

  @override
  @neverInline
  String downloadUrl(String sessionId, String fileId, String app, String version, String action, String pin) =>
      'http://$ip:$port/api/$app/$version/$action?sessionId=$sessionId&fileId=$fileId&pin=$pin';
}

class HttpsAddress extends DeviceAddress {
  HttpsAddress(super.ip, super.port);

  @override
  @neverInline
  String url(String sessionId, String fileId, String app, String version, String action, String token) =>
      'https://$ip:$port/api/$app/$version/$action?sessionId=$sessionId&fileId=$fileId&token=$token';

  @override
  @neverInline
  String urlOnPort(int otherPort) => 'https://$ip:$otherPort';

  @override
  @neverInline
  String urlOfPath(String path) => 'https://$ip:$port/$path';

  @override
  @neverInline
  String downloadUrl(String sessionId, String fileId, String app, String version, String action, String pin) =>
      'https://$ip:$port/$fileId?pin=$pin';
}

@neverInline
String callWithArgumentsInRegistersAndOnStack(DeviceAddress address, String sessionId, String fileId, String token) =>
    address.url(sessionId, fileId, 'localsend', 'v2', 'upload', token);

@neverInline
String callWithInt(DeviceAddress address, int port) => address.urlOnPort(port);

@neverInline
String callWithEvenInt(DeviceAddress address) => address.urlOnPort(8080);

@neverInline
String callOnEitherObject(bool isHttps, String ip, int port) {
  final address = isHttps ? HttpsAddress(ip, 443) : HttpAddress(ip, 80);
  return address.urlOnPort(port);
}

@neverInline
String callPassingOnArgumentOnStack(
        DeviceAddress address, String sessionId, String fileId, String app, String version, String action, String pin) =>
    address.downloadUrl(sessionId, fileId, app, version, action, pin);

abstract class InterfaceBase {
  int compute(int value);
}

abstract class InterfaceReader implements InterfaceBase {}

abstract class InterfaceShared implements InterfaceBase {
  @override
  @neverInline
  int compute(int value) => value + 2;
}

class InterfaceChild extends InterfaceShared implements InterfaceReader {}

@neverInline
int Function(InterfaceReader) withInterfaceInput(int value) => (reader) => reader.compute(value);

@neverInline
int inheritedInterfaceCall(int value) => withInterfaceInput(value)(InterfaceChild());

class Peer {
  final HttpAddress address;

  Peer(this.address);

  @neverInline
  int get addressNumber => address.hashCode;
}

class HttpStatus {
  final int code;

  HttpStatus(this.code);

  @override
  bool operator ==(Object other) => other is HttpStatus && other.code == code;

  @override
  int get hashCode => code;
}

class CertificatePair {
  final String certificate;
  final String privateKey;

  CertificatePair(this.certificate, this.privateKey);

  @override
  int get hashCode => certificate.hashCode ^ privateKey.hashCode;
}

class FileNames {
  final String name;
  final String type;

  FileNames(this.name, this.type);

  @override
  int get hashCode => name.hashCode ^ type.hashCode;
}

@neverInline
int shareHash(String name, ShareMethod method) => name.hashCode ^ method.hashCode;

enum ShareMethod { link, direct }

class Temperature {
  double _celsius = 0;

  @neverInline
  double get fahrenheit => _celsius * 9 / 5 + 32;

  @neverInline
  set fahrenheit(double value) => _celsius = (value - 32) * 5 / 9;

  @neverInline
  String inCelsius() => 'Celsius: $_celsius';
}

@neverInline
double instanceSetter(double fahrenheit) {
  final temperature = Temperature()..fahrenheit = fahrenheit;
  return temperature.fahrenheit;
}

@neverInline
String createWithZeroDouble() => Temperature().inCelsius();

class Matrix {
  final List<double> _values = List.filled(4, 0);

  @neverInline
  double operator [](int index) => _values[index];

  @neverInline
  void operator []=(int index, double value) => _values[index] = value;
}

@neverInline
double indexOperators(int index, double value) {
  final matrix = Matrix();
  matrix[index] = value;
  return matrix[index];
}

class NetworkStatus {
  final String peerName;

  NetworkStatus(this.peerName);

  @neverInline
  String get summary => 'Connected to $peerName';

  @neverInline
  String callOfGetterWithEqualOverride() => 'Status: $summary';
}

class OfflineStatus extends NetworkStatus {
  OfflineStatus() : super('');

  @override
  @neverInline
  String get summary => 'Not connected';
}

class Notice {
  @neverInline
  String get title => 'Update available';

  @neverInline
  String callOfGetterWithEqualOverride() => 'Notice: $title';
}

class OfflineNotice extends Notice {
  @override
  @neverInline
  String get title => 'Not connected';
}

class Animal {
  final String name;

  Animal(this.name);

  @neverInline
  String describe() => 'An animal called $name';

  @neverInline
  num get rating => 0.5;
}

class Dog extends Animal {
  final bool goodBoy;

  Dog(super.name, {this.goodBoy = true});

  @override
  @neverInline
  String describe() => '${super.describe()}, a ${goodBoy ? 'good' : 'naughty'} dog';

  @override
  @neverInline
  num get rating => goodBoy ? 9 : 5;
}

@neverInline
String superCall(String name) => Dog(name).describe();

@neverInline
double smallIntToDouble(Dog dog) => dog.rating / 2;

@neverInline
Animal superParameters(String name, bool goodBoy) => Dog(name, goodBoy: goodBoy);

final defaults = {'theme': 'dark'};

class Settings {
  @neverInline
  String? valueOf(String key) => defaults[key];

  @neverInline
  String valueOrKey(String key) => defaults[key] ?? key;
}

@neverInline
String instanceMethodReadingTopLevel(String key) => Settings().valueOrKey(key);

class ThemeDescription {
  String? name;
  String? sentence;

  @neverInline
  void fill() {
    name = extensionGetter();
    sentence = defaultThemeSentence;
  }
}

@neverInline
String fieldStores() {
  final description = ThemeDescription()..fill();
  return '${description.name}: ${description.sentence}';
}

@neverInline
ThemeDescription objectWithDefaultInField(String name, String? sentence) => ThemeDescription()
  ..name = name
  ..sentence = sentence ?? name;

@neverInline
String? replacedName(ThemeDescription description, bool isReplaced) {
  String? name = description.name;
  if (isReplaced) {
    description.name = 'light';
  } else {
    name = null;
  }
  return name;
}

@neverInline
String replacedNameOrNone(ThemeDescription description, bool isReplaced) => replacedName(description, isReplaced) ?? 'none';

class ParentClass {
  String? value;

  @neverInline
  void overriddenMethod() {
    value = 'parent';
  }

  @neverInline
  void inheritedMethod() {
    value = 'inherited';
  }
}

class ChildClass extends ParentClass {
  @override
  @neverInline
  void overriddenMethod() {
    super.overriddenMethod();
    inheritedMethod();
  }

  @neverInline
  Object localFunctionNamedLikeInheritedMethod() {
    void inheritedMethod() => print('local');

    this.inheritedMethod();
    return inheritedMethod;
  }
}

class Session {
  String status = 'signed out';
  late final String token = _signIn();

  @neverInline
  String _signIn() {
    status = 'signed in';
    return 'secret';
  }

  @neverInline
  Map<String, Object> toMap() {
    final token = this.token;
    final status = this.status;
    return {'status': status, 'token': token};
  }
}

@neverInline
Map<String, Object> lateFieldWithInitializer() => Session().toMap();

@neverInline
String lateFieldWithUnusedValue() {
  final session = Session();
  session.token;
  return session.status;
}

class Connection {
  late String host;

  @neverInline
  String describe() => 'Connected to $host';
}

@neverInline
String lateFieldWithoutInitializer(String host) {
  final connection = Connection()..host = host;
  return connection.describe();
}

class Upload {
  final String file;
  late String folder;
  late final String receiver;

  @neverInline
  Upload(this.file);

  @neverInline
  Upload.scan(int number, {String extension = 'pdf'}) : file = 'scan_$number.$extension';

  @neverInline
  void saveIn(String folder) => this.folder = folder;

  @neverInline
  String path() => '$folder/$file';

  @neverInline
  void sendTo(String receiver) => this.receiver = receiver;

  @neverInline
  void sendToTwo(String first, String second) {
    receiver = first;
    receiver = second;
  }
}

@neverInline
String lateFieldLeftUnsetByConstructor(String folder, String file) {
  final upload = Upload(file)..saveIn(folder);
  return upload.path();
}

@neverInline
int? fieldOfLateFieldReadBeforeCondition(Upload upload, bool isNeeded) {
  final length = upload.folder.length;
  if (!isNeeded) return null;
  return length;
}

@neverInline
String lateFieldAsFallback(String? folder, Upload upload) => folder ?? upload.folder;

@neverInline
String lateFinalFieldAssignment(Upload upload, String receiver) {
  upload.sendTo(receiver);
  return upload.receiver;
}

@neverInline
void lateFinalFieldAssignedTwice(Upload upload, String first, String second) => upload.sendToTwo(first, second);

class Download {
  late String folder;

  @neverInline
  Download(String? folder) {
    if (folder != null) {
      this.folder = folder;
    }
  }
}

@neverInline
Download lateFieldSetOnOnePathOfConstructor(String? folder) => Download(folder);

class ImageUpload extends Upload {
  @neverInline
  ImageUpload(String name) : super('$name.png');

  @preferInline
  ImageUpload.fromCamera(int number) : super('IMG_$number.jpg');

  @preferInline
  ImageUpload.scan(super.number, {super.extension}) : super.scan();
}

class PixelImage {
  @pragma('vm:entry-point')
  final int rowStride;
  int byteCount = 0;

  @neverInline
  PixelImage(int width, int height, int bitsPerPixel)
      : rowStride = (width * bitsPerPixel / 8).ceil() {
    byteCount = rowStride * height;
  }
}

@neverInline
PixelImage finalFieldReadInConstructorBody(int width, int height, int bitsPerPixel) =>
    PixelImage(width, height, bitsPerPixel);

@neverInline
ImageUpload superConstructorCall(String name) => ImageUpload(name);

@neverInline
ImageUpload superConstructorCallOfInlinedConstructor(int number) => ImageUpload.fromCamera(number);

@neverInline
ImageUpload namedSuperConstructorCallOfInlinedConstructor(int number) => ImageUpload.scan(number, extension: 'png');

class MissingFileError extends StateError {
  MissingFileError(super.message);
}

@neverInline
StateError superConstructorOfSdkClass(String file) => MissingFileError(file);

class Mapper {
  final List<String> subtypes = [];

  @neverInline
  Mapper();
}

class NamedMapper extends Mapper {
  final String id;

  NamedMapper(this.id);
}

@neverInline
NamedMapper implicitSuperConstructorCall(String id) => NamedMapper(id);

@neverInline
NamedMapper? implicitSuperConstructorCallInTry(String id) {
  try {
    return NamedMapper(id);
  } on StateError {
    return null;
  }
}

class SortedMapper extends NamedMapper {
  @neverInline
  SortedMapper(super.id);
}

@neverInline
NamedMapper implicitSuperConstructorCallInConstructor(String id) => SortedMapper(id);

class TrayIcon {
  bool isShown = false;

  @neverInline
  TrayIcon();

  @neverInline
  void show() {
    isShown = true;
  }
}

class AppWindow {
  bool isOpen = false;

  @neverInline
  AppWindow();

  @neverInline
  void open() {
    isOpen = true;
  }
}

class Desktop {
  late TrayIcon trayIcon;
  late AppWindow window;
}

@neverInline
void callsOfMethodsWithEqualCode(Desktop desktop) {
  desktop.trayIcon.show();
  desktop.window.open();
}

@neverInline
bool fieldOfLateFieldOnEachPath(Desktop desktop, bool isInTray) => isInTray ? desktop.trayIcon.isShown : desktop.window.isOpen;

@neverInline
TrayIcon createShownTrayIcon() => TrayIcon()..show();

@neverInline
AppWindow createOpenWindow() => AppWindow()..open();

class Speaker {
  int volume = 75;

  @neverInline
  void mute() {
    volume = 0;
  }
}

class Microphone {
  int gain = 75;

  @neverInline
  void turnOff() {
    gain = 0;
  }
}

@neverInline
Microphone createMicrophone() => Microphone();

class VideoCall {
  final microphone = Microphone();
  final spareMicrophone = createMicrophone();
  Object sharedItem = Box('');

  @neverInline
  void turnOffMicrophones() {
    microphone.turnOff();
    spareMicrophone.turnOff();
  }

  @neverInline
  bool isLabelOfSharedItem(Object? value) => (sharedItem as Labeled<String>).isLabelOrFuture(value);
}

class Lamp {
  int brightness = 2;

  @neverInline
  void brighten() {
    brightness = 3;
  }
}

@neverInline
Lamp createBrightLamp() => Lamp()..brighten();

class Fan {
  int speed = 1;

  // Has the same machine code as Lamp.brighten.
  @neverInline
  void speedUp() {
    speed = 3;
  }
}

@neverInline
Fan createFastFan() => Fan()..speedUp();

class Room {
  Room(this.fan, this.lamp);

  final Fan fan;
  final Lamp lamp;

  @neverInline
  void coolDown() => fan.speedUp();

  @neverInline
  void lightUp() => lamp.brighten();
}

@neverInline
Room createRoom(Fan fan, Lamp lamp) => Room(fan, lamp);

abstract class Translations {
  String get online;

  String get name;

  String get nameOfFavorite;
}

class GermanTranslations extends Translations {
  @override
  @neverInline
  String get online => 'Online';

  @override
  @neverInline
  String get name => 'Name';

  @override
  @neverInline
  String get nameOfFavorite => 'Name';
}

class DutchTranslations extends Translations {
  @override
  @neverInline
  String get online => 'Online';

  @override
  @neverInline
  String get name => 'Naam';

  @override
  @neverInline
  String get nameOfFavorite => 'Apparaatnaam';
}

class FrenchTranslations extends Translations {
  @override
  @neverInline
  String get online => 'En ligne';

  @override
  @neverInline
  String get name => 'Nom';

  @override
  @neverInline
  String get nameOfFavorite => 'Alias';
}

@neverInline
String gettersWithEqualCode(Translations translations) =>
    '${translations.online}, ${translations.name}, ${translations.nameOfFavorite}';

class SelectedFiles extends Iterable<String> {
  final List<String> names;

  SelectedFiles(this.names);

  @override
  Iterator<String> get iterator => names.iterator;

  @override
  @neverInline
  String toString() => names.join(', ');
}

class ReceivedFiles extends Iterable<String> {
  final List<String> names;

  ReceivedFiles(this.names);

  @override
  Iterator<String> get iterator => names.iterator;

  @override
  @neverInline
  String toString() => names.join(', ');
}

@neverInline
String overridesWithEqualCode(Iterable<String> files) => files.toString();

class PriceFormatter {
  final String currency;

  PriceFormatter(this.currency);

  @neverInline
  static String formatCents(int cents) => '${cents ~/ 100}.${(cents % 100).toString().padLeft(2, '0')}';

  @neverInline
  String format(int cents) => '$currency ${formatCents(cents)}';

  @neverInline
  String addUnit(String amount, {String unit = 'euro'}) => '$amount $unit';
}

class Profile {
  final String name;
  final int age;
  final String? email;

  const Profile({required this.name, required this.age, this.email});

  @neverInline
  Profile copyWith({String? name, int? age, String? email}) =>
      Profile(name: name ?? this.name, age: age ?? this.age, email: email ?? this.email);
}

@neverInline
Profile copyWith(Profile profile, int age) => profile.copyWith(age: age);

class Logger {
  static final _instance = Logger._();
  final List<String> lines = [];

  Logger._();

  factory Logger() => _instance;
}

@neverInline
Logger singletonFactory() => Logger();

class Vehicle {
  final int wheels;

  Vehicle.withWheels(this.wheels);

  @neverInline
  factory Vehicle(String name) => name == 'bicycle' ? Vehicle.withWheels(2) : Car(5);
}

class Car extends Vehicle {
  final int seats;

  Car(this.seats) : super.withWheels(4);
}

@neverInline
Vehicle factoryOfSuperclass(String name) => Vehicle(name);

@neverInline
Car subclassOfClassWithFactory(int seats) => Car(seats);

class PlatformInterface {
  static PlatformInterface _instance = PlatformInterface();

  static PlatformInterface get instance => _instance;

  static set instance(PlatformInterface instance) => _instance = instance;
}

class Notifier {
  late String _state;

  String get state => _state;

  set state(String value) => _state = value;
}

class ScanNotifier {
  static ScanNotifier? _active;

  static ScanNotifier? get active => _active;

  @neverInline
  static set active(ScanNotifier? notifier) => _active = notifier;

  bool _isScanning = false;
  int scanCount = 0;

  set isScanning(bool value) => _setScanning(value);

  @neverInline
  void _setScanning(bool value) {
    if (value && !_isScanning) {
      scanCount++;
    }
    _isScanning = value;
  }
}

@neverInline
void staticSetter(ScanNotifier notifier) => ScanNotifier.active = notifier;

String windowTitle(String app, String page) => _joined(app, page);

String Function(String, String) get titleFormatter => _joined;

@neverInline
bool isTitleFormatter(Object formatter) => formatter == _joined;

@neverInline
String _joined(String app, String page) => '$app - $page';

class UnparsedFrame {
  @pragma('vm:entry-point')
  final Uri uri = Uri(path: 'unparsed');
  @pragma('vm:entry-point')
  final String library = 'unparsed';
  @pragma('vm:entry-point')
  final String? package = null;
  @pragma('vm:entry-point')
  final String member;

  @neverInline
  UnparsedFrame(this.member);

  @override
  @neverInline
  String toString() => '$member ($uri)';
}

@neverInline
String fieldsWithFixedValues(String member) => UnparsedFrame(member).toString();

@neverInline
String? fieldOfObjectOrNull(bool isUnparsed, String member) => (isUnparsed ? UnparsedFrame(member) : null)?.member;

int packedOrders = 0;

@neverInline
void packOrder() => packedOrders++;

class Order {
  int itemsToPack;

  @neverInline
  Order(this.itemsToPack) {
    packOrder();
    itemsToPack = 0;
  }
}

@neverInline
int fieldSetByParameterAndAgain(int itemsToPack) => Order(itemsToPack).itemsToPack;

@neverInline
String? callTitle(String? Function() title) => title();

class Window {
  String? oldTitle;
  String? title;

  @neverInline
  Window(String newTitle) {
    oldTitle = callTitle(() => title);
    title = newTitle;
  }
}

@neverInline
List<String?> fieldSetAfterClosureReadsIt(String title) {
  final window = Window(title);
  return [window.oldTitle, window.title];
}

@neverInline
String staticMethodCall(int cents) => PriceFormatter.formatCents(cents);

@neverInline
String instanceMethodCall(String currency, int cents) => PriceFormatter(currency).format(cents);

@neverInline
List<String> instanceMethodIgnoringReceiver(PriceFormatter formatter, String amount, String unit) =>
    [formatter.addUnit(amount), formatter.addUnit(amount, unit: unit)];

/// Creates the objects that the features above receive, as the compiler would otherwise conclude that they can't exist.
@entryPoint
List<Object> createClassesArguments() => [const Profile(name: '', age: 0)];

@entryPoint
void exerciseClasses() {
  use(generativeConstructor(unknown(), unknown()));
  use(constConstructor());
  use(redirectingConstructor());
  use(initializerList(unknown()));
  use(factoryConstructor(unknown()));
  use(fieldRead(unknown()));
  use(instanceGetter(unknown()));
  use(binaryOperator(unknown(), unknown()));
  use(unaryOperator(unknown()));
  use(equalityOperator(unknown(), unknown()));
  use(hashCodeOverride(unknown()));
  use(shareHash(unknown(), unknown<bool>() ? ShareMethod.link : ShareMethod.direct));
  use(hashCodesOfTwoObjects(unknown(), unknown()));
  use(toStringOverride(unknown()));
  use(objectHashCode(HttpAddress(unknown(), unknown())));
  use(objectHashCode(HttpsAddress(unknown(), unknown())));
  use(objectHashCode(HttpStatus(unknown())));
  use(objectHashCode(CertificatePair(unknown(), unknown())));
  use(objectHashCode(FileNames(unknown(), unknown())));
  use(callWithArgumentsInRegistersAndOnStack(HttpAddress(unknown(), unknown()), unknown(), unknown(), unknown()));
  use(callWithArgumentsInRegistersAndOnStack(HttpsAddress(unknown(), unknown()), unknown(), unknown(), unknown()));
  use(HttpAddress(unknown(), unknown()).callAfterTypeTest(unknown(), unknown()));
  use(HttpsAddress(unknown(), unknown()).callAfterTypeTest(unknown(), unknown()));
  use(callPassingOnArgumentOnStack(
      HttpAddress(unknown(), unknown()), unknown(), unknown(), unknown(), unknown(), unknown(), unknown()));
  use(callPassingOnArgumentOnStack(
      HttpsAddress(unknown(), unknown()), unknown(), unknown(), unknown(), unknown(), unknown(), unknown()));
  use(inheritedInterfaceCall(unknown()));
  use(callWithInt(HttpAddress(unknown(), unknown()), unknown()));
  use(callWithInt(HttpsAddress(unknown(), unknown()), unknown()));
  use(callOnEitherObject(unknown(), unknown(), unknown()));
  use(callWithEvenInt);
  use(callWithEvenInt(HttpAddress(unknown(), unknown())));
  use(callWithEvenInt(HttpsAddress(unknown(), unknown())));
  use(HttpAddress(unknown(), unknown()).url(unknown(), unknown(), unknown(), unknown(), unknown(), unknown()));
  use(HttpsAddress(unknown(), unknown()).url(unknown(), unknown(), unknown(), unknown(), unknown(), unknown()));
  use(Peer(HttpAddress(unknown(), unknown())).addressNumber);
  use(instanceSetter(unknown()));
  use(createWithZeroDouble());
  use(indexOperators(unknown(), unknown()));
  use(superCall(unknown()));
  use(smallIntToDouble(Dog(unknown(), goodBoy: unknown())));
  use(Animal(unknown()));
  use(unknown<Animal>().rating);
  use(superParameters(unknown(), unknown()));
  use(instanceMethodReadingTopLevel(unknown()));
  use(fieldStores());
  use(objectWithDefaultInField(unknown(), unknown()));
  use(replacedName(unknown(), unknown()));
  use(replacedNameOrNone(unknown(), unknown()));
  final child = ChildClass()..overriddenMethod();
  use(child.localFunctionNamedLikeInheritedMethod());
  use(child.value);
  use(lateFieldWithInitializer());
  use(lateFieldWithUnusedValue());
  use(lateFieldWithoutInitializer(unknown()));
  use(lateFieldLeftUnsetByConstructor(unknown(), unknown()));
  use(fieldOfLateFieldReadBeforeCondition(Upload(unknown()), unknown()));
  use(lateFieldAsFallback(unknown(), Upload(unknown())));
  use(lateFieldSetOnOnePathOfConstructor(unknown()).folder);
  use(lateFinalFieldAssignment(Upload(unknown()), unknown()));
  lateFinalFieldAssignedTwice(Upload(unknown()), unknown(), unknown());
  use(finalFieldReadInConstructorBody(unknown(), unknown(), unknown()).byteCount);
  use(superConstructorCall(unknown()));
  use(superConstructorCallOfInlinedConstructor(unknown()));
  use(namedSuperConstructorCallOfInlinedConstructor(unknown()));
  use(superConstructorOfSdkClass(unknown()).message);
  use(Upload.scan(unknown()));
  staticSetter(unknown());
  use(ScanNotifier.active?.scanCount);
  use(implicitSuperConstructorCall(unknown()).subtypes);
  use(implicitSuperConstructorCall(unknown()).id);
  use(implicitSuperConstructorCallInTry(unknown())?.id);
  use(implicitSuperConstructorCallInConstructor(unknown()).id);
  final desktop = Desktop()..trayIcon = TrayIcon()..window = AppWindow();
  callsOfMethodsWithEqualCode(desktop);
  use(fieldOfLateFieldOnEachPath(desktop, unknown()));
  use(desktop.trayIcon.isShown);
  use(desktop.window.isOpen);
  // The app keeps the names of both methods because closures are made of them.
  use(desktop.trayIcon.show);
  use(desktop.window.open);
  use(createShownTrayIcon());
  use(createOpenWindow());
  final videoCall = VideoCall()..turnOffMicrophones();
  use(videoCall.microphone.gain);
  use(videoCall.spareMicrophone.gain);
  videoCall.sharedItem = unknown();
  use(videoCall.isLabelOfSharedItem(unknown()));
  use(createBrightLamp());
  use(createFastFan());
  final room = createRoom(unknown(), unknown())..coolDown()..lightUp();
  use(room.fan.speed);
  use(room.lamp.brightness);
  final speaker = Speaker();
  // The app keeps the names of both methods because closures are made of them.
  use(speaker.mute);
  use(videoCall.microphone.turnOff);
  use(speaker.volume);
  use(gettersWithEqualCode(GermanTranslations()));
  use(gettersWithEqualCode(DutchTranslations()));
  use(gettersWithEqualCode(FrenchTranslations()));
  use(gettersWithEqualCode);
  use(overridesWithEqualCode(SelectedFiles(unknown())));
  use(overridesWithEqualCode(ReceivedFiles(unknown())));
  use(NetworkStatus(unknown()).callOfGetterWithEqualOverride());
  use(OfflineStatus().callOfGetterWithEqualOverride());
  use(Notice().callOfGetterWithEqualOverride());
  use(OfflineNotice().callOfGetterWithEqualOverride());
  use(copyWith(unknown(), unknown()));
  use(singletonFactory());
  use(factoryOfSuperclass(unknown()));
  use(subclassOfClassWithFactory(unknown()));
  use(fieldsWithFixedValues(unknown()));
  use(fieldOfObjectOrNull(unknown(), unknown()));
  use(fieldSetByParameterAndAgain(unknown()));
  use(fieldSetAfterClosureReadsIt(unknown()));
  use(staticMethodCall(unknown()));
  use(instanceMethodCall(unknown(), unknown()));
  use(instanceMethodIgnoringReceiver(unknown(), unknown(), unknown()));
}
