import 'dart:async';
import 'dart:io';

import 'classes.dart';
import 'support.dart';

abstract class Shape {
  const Shape();

  double area();

  @neverInline
  String describe() => 'A shape with area ${area()}';
}

class Square extends Shape {
  final double side;

  const Square(this.side);

  @override
  @neverInline
  double area() => side * side;

  @neverInline
  double Function() prismVolume(Shape base) => () => base.area() * side;
}

class Circle extends Shape {
  final double radius;

  Circle(this.radius);

  @override
  @neverInline
  double area() => 3.14159 * radius * radius;
}

@neverInline
double abstractMethodCall(Shape shape) => shape.area();

class WebServer {
  @neverInline
  int port(int httpVersion) => httpVersion == 1 ? 80 : 443;
}

class ConfiguredServer extends WebServer {
  final int configuredPort;

  ConfiguredServer(this.configuredPort);

  @override
  @neverInline
  int port(int httpVersion) => configuredPort;
}

@neverInline
int portOfServer(WebServer server, int httpVersion) => server.port(httpVersion);

@neverInline
double areaOfTwoCopies(Shape shape, Shape copy) {
  use(() => copy);
  copy = shape;
  return shape.area() + copy.area();
}

@neverInline
double areaCalledTwice(Shape shape, String margin) {
  final hasMargin = margin.isNotEmpty;
  final area = shape.area();
  return hasMargin ? area + shape.area() : area;
}

@neverInline
String inheritedMethodCall(double side) => Square(side).describe();

@neverInline
String methodCallOnResult(double side) => Square(side).describe().toUpperCase();

@neverInline
String constantWithZeroDouble(bool isKnown, double side) => 'Side: ${(isKnown ? Square(side) : const Square(0)).side}';

@neverInline
List<Shape> subclasses(double size) => [Square(size), Circle(size)];

abstract interface class Named {
  String get name;
}

class Person implements Named {
  @override
  final String name;

  Person(this.name);
}

@neverInline
String interfaceGetter(Named named) => named.name;

abstract class Computable<E> {
  int compute(int value);
}

abstract class ComputationReader<E> implements Computable<E> {}

abstract class ComputationShared<E> implements Computable<E> {
  @override
  @neverInline
  int compute(int value) => value + 2;
}

class ComputationChild<E> extends ComputationShared<E> implements ComputationReader<E> {}

@neverInline
int Function(ComputationReader<int>) computeWithInput(int value) => (reader) => reader.compute(value);

@neverInline
int computeThroughInterface(int value) => computeWithInput(value)(ComputationChild<int>());

abstract class HiddenMarker {}

abstract class HiddenToken implements HiddenMarker {}

abstract class HiddenParent implements HiddenMarker {
  @neverInline
  int hiddenValue(int value) => value + 3;
}

class HiddenItem extends HiddenParent implements HiddenToken {}

@neverInline
int Function(HiddenToken) hiddenWithInput(int value) => (token) => (token as HiddenItem).hiddenValue(value);

@neverInline
int hiddenAfterCast(int value) => hiddenWithInput(value)(HiddenItem());

@neverInline
Named implementsInterface(String name) => Person(name);

abstract interface class Preferences {
  String read(String key);
}

class SavedPreferences implements Preferences {
  final Map<String, String> valueOfKey;

  SavedPreferences(this.valueOfKey);

  @override
  @neverInline
  String read(String key) => valueOfKey[key] ?? 'default';
}

@neverInline
String Function(Preferences) interfaceMethodWithOneImplementation(String key) => (preferences) => preferences.read(key);

abstract class FolderPath {
  String get last;
}

class AlbumPath extends FolderPath with Iterable<String> {
  final List<String> folders;

  AlbumPath(this.folders);

  @override
  Iterator<String> get iterator => folders.iterator;
}

@neverInline
String Function(FolderPath) getterOfSdkMixin(String prefix) => (path) => prefix + path.last;

@neverInline
String Function(Uri) getterOfSdkInterface(String address) => (uri) => uri.scheme + address;

mixin Greeter {
  String get name;

  @neverInline
  String greet() => 'Hello, $name';
}

mixin LoudGreeter on Greeter {
  @neverInline
  String greetLoudly() => greet().toUpperCase();
}

class Host with Greeter, LoudGreeter {
  @override
  final String name;

  Host(this.name);
}

@neverInline
String mixinMethod(String name) => Host(name).greet();

@neverInline
String mixinOnMixin(String name) => Host(name).greetLoudly();

mixin Folder {
  String get path;

  @neverInline
  String describe() => 'Folder $path';
}

mixin HiddenFolder on Folder {
  @neverInline
  String describeHidden() => 'Hidden folder $path';
}

class CacheFolder with Folder, HiddenFolder {
  final String app;

  CacheFolder(this.app);

  @override
  @neverInline
  String get path => '/data/$app/cache';
}

@neverInline
String getterCalledByTwoMixins(String app) {
  final folder = CacheFolder(app);
  return '${folder.describe()}, ${folder.describeHidden()}';
}

abstract class Transfer {
  int files;

  Transfer(this.files);

  void advance();

  String label();

  String labelFor<D extends Object>(D device);

  @override
  @neverInline
  String toString() {
    advance();
    return label();
  }
}

class ActiveTransfer extends Transfer {
  ActiveTransfer(super.files);

  @override
  @neverInline
  void advance() => files -= 1;

  @override
  @neverInline
  String label() => '$files files left';

  @override
  @neverInline
  String labelFor<D extends Object>(D device, [int? speed]) => '$files files for $device${speed == null ? '' : ' at $speed MB/s'}';
}

class BatchTransfer extends Transfer {
  BatchTransfer(super.files);

  @override
  @neverInline
  void advance() => files -= 10;

  @override
  @neverInline
  String label() => '$files files left, 10 at a time';

  @override
  @neverInline
  String labelFor<D extends Object>(D device) => '$files files for $device, 10 at a time';
}

@neverInline
String Function(Transfer) abstractMethodWithDifferentOverrides(String device) => (transfer) => transfer.labelFor<String>(device);

@neverInline
String callWithOptionalParameterOfOverride(ActiveTransfer transfer, String device, int speed) => transfer.labelFor<String>(device, speed);

abstract class PageState<W> {
  final String route;

  PageState(this.route);
}

mixin RouteTitle<W> on PageState<W> {
  late final String title = 'Page $route';

  @neverInline
  String get heading => '# $title';
}

class ChatPageState extends PageState<String> with RouteTitle<String> {
  ChatPageState(super.route);
}

class YearPageState extends PageState<int> with RouteTitle<int> {
  YearPageState(super.route);
}

@neverInline
List<String> mixinOfTwoClasses(String route) => [ChatPageState(route).heading, YearPageState(route).heading];

extension SettingsWithFallbacks on Settings {
  @neverInline
  String get theme => valueOf('theme') ?? 'light';

  @neverInline
  String get language => valueOf('language') ?? 'en';
}

@neverInline
String extensionGetter() => Settings().theme;

@neverInline
String secondExtensionGetter() => Settings().language;

extension IntFileSize on int {
  @neverInline
  String get asKilobytes => '${(this / 1000).toStringAsFixed(1)} KB';

  @neverInline
  int timesTwo() => this * 2;
}

@neverInline
String extensionGetterOnInt(int bytes) => bytes.asKilobytes;

@neverInline
int extensionMethodOnInt(int value) => value.timesTwo();

extension DistanceText on double {
  @neverInline
  String get asKilometers => '${(this / 1000).toStringAsFixed(1)} km';
}

@neverInline
String extensionGetterOnDouble(double meters) => meters.asKilometers;

String storageFolder = 'Download';

extension SettingsWithFolder on Settings {
  @neverInline
  String get folder => storageFolder;
}

@neverInline
String extensionGetterIgnoringReceiver() => Settings().folder;

extension RememberedNames on String {
  static final _names = <String>[];

  @neverInline
  List<String> remember() {
    _names.add(this);
    return _names;
  }
}

@neverInline
List<String> staticFieldOfExtension(String name) => name.remember();

extension IntListSumOfSquares on List<int> {
  @neverInline
  int get sumOfSquares {
    var total = 0;
    for (final value in this) {
      total += value * value;
    }
    return total;
  }
}

extension FirstOrDefault<T> on List<T> {
  @neverInline
  T firstOr(T fallback) => isEmpty ? fallback : first;
}

extension WithoutNulls<T extends Object> on List<T?> {
  @neverInline
  Iterable<T> get withoutNulls => whereType<T>();
}

@neverInline
int extensionOnListOfInt(List<int> numbers) => numbers.sumOfSquares;

@neverInline
String genericExtension(List<String> names) => names.firstOr('nobody');

@neverInline
Iterable<String> genericExtensionGetter(List<String?> names) => names.withoutNulls;

extension type UserId(int value) {
  @neverInline
  bool get isValid => value > 0;
}

@neverInline
bool extensionType(int value) => UserId(value).isValid;

sealed class Result {
  String get message;

  @neverInline
  String fieldOfSubclass() => message;
}

class Success extends Result {
  final String value;

  Success(this.value);

  @override
  String get message => value;
}

class Failure extends Result {
  final String error;

  Failure(this.error);

  late final String _message = 'Failure: $error';

  @override
  String get message => _message;
}

@neverInline
String sealedClassSwitch(Result result) => switch (result) {
  Success(:final value) => 'Success: $value',
  Failure(:final error) => 'Failure: $error',
};

final class Configuration {
  final String name;

  Configuration(this.name);
}

base class Repository {
  @neverInline
  String load() => 'data';
}

base class CachedRepository extends Repository {
  @override
  @neverInline
  String load() => 'cached ${super.load()}';
}

@neverInline
String finalClass(String name) => Configuration(name).name.toUpperCase();

@neverInline
String baseClassOverride() => CachedRepository().load();

class Box<T> {
  final T value;

  Box(this.value);

  @neverInline
  Box<R> map<R>(R Function(T value) transform) => Box(transform(value));

  @neverInline
  Future<T> valueAfter(Duration delay) async {
    await Future<void>.delayed(delay);
    return value;
  }

  @neverInline
  Future<List<T>> listAfter(Duration delay) async {
    await Future<void>.delayed(delay);
    return [value];
  }
}

@neverInline
Box<int> genericClass(Box<String> box) => box.map((value) => value.length);

class NumberBox<T extends num> {
  final T value;

  NumberBox(this.value);

  @neverInline
  double half() => value / 2;
}

class Labeled<T> {
  final T label;

  Labeled(this.label);

  @neverInline
  bool isLabelOrFuture(Object? value) => value is FutureOr<T>;

  @neverInline
  Iterable<T> classTypeArgumentPassedOn(Iterable<Object?> items) => items.whereType<T>();

  @neverInline
  Iterable<List<T>> classTypeArgumentInListTypePassedOn(Iterable<Object?> items) => items.whereType<List<T>>();

  @neverInline
  String describeWithType() => 'Labeled<$T>($label)';

  @neverInline
  Labeled<T> withLabel(T other) => Labeled(other);

  @neverInline
  Labeled<List<T>> withLabels(List<T> labels) => Labeled(labels);

  @neverInline
  T Function() closureReturningClassType() => () => label;

  @preferInline
  T Function() inlinedClosureReturningClassType() => () => label;

  @preferInline
  bool Function(T) inlinedClosureTakingClassType() => (other) => other == label;

  @preferInline
  Labeled<T> copy() => Labeled(label);

  @preferInline
  T castToLabel(Object? value) => value as T;

  @preferInline
  Labeled<T?> copyWithNullableType() => Labeled(label);

  @preferInline
  List<T?> twoNulls() => List.filled(2, null);

  @preferInline
  List<T> addToNewList() => <T>[]..add(label);
}

class DatedLabel<D, T> extends Labeled<T> {
  final D? date;

  DatedLabel(super.label, this.date);

  @neverInline
  factory DatedLabel.withoutDate(T label) => DatedLabel(label, null);

  @preferInline
  D castToDate(Object? value) => value as D;
}

class LabeledList<E> extends Labeled<List<E>> {
  LabeledList(super.label);

  @neverInline
  bool Function(List<E>) closureOfInlinedSuperclassMethod() => inlinedClosureTakingClassType();

  @neverInline
  List<Object?> twoCopiesByInlinedSuperclassMethod() => [copy(), copy()];

  @neverInline
  Object? castByInlinedSuperclassMethod(Object? value) => castToLabel(value);
}

class LabelCheck<T> {
  final bool Function(T) isLabel;

  @preferInline
  LabelCheck(T label) : isLabel = ((other) => other == label);
}

class LabelReader<T> {
  final LabelCheck<T> check;

  LabelReader(this.check);

  @preferInline
  bool reads(T label) => check.isLabel(label);
}

class LabelPair<A, B> {
  final A first;
  final B second;

  LabelPair(this.first, this.second);

  @neverInline
  LabelCheck<A> checkOfFirst() => LabelCheck(first);
}

@neverInline
Labeled<Object?> copyWithTypeArgumentOfObject(Labeled<Object?> labeled) => labeled.copy();

@neverInline
Labeled<Object?> copyWithNullableTypeArgumentOfObject(Labeled<Object?> labeled) => labeled.copyWithNullableType();

@neverInline
List<Object?> listWithTypeArgumentOfObject(Labeled<Object?> labeled) => labeled.twoNulls();

@neverInline
List<Object?> addToNewListWithTypeArgumentOfObject(Labeled<Object?> labeled) => labeled.addToNewList();

@neverInline
Object? castToTypeArgumentOfObject(Labeled<Object?> labeled, Object? value) => labeled.castToLabel(value);

@neverInline
bool castToFunctionTakingTypeArgumentOfObject(LabelReader<Object?> reader, Object? label) => reader.reads(label);

@neverInline
Object? castToTypeArgumentOfNewObject<T>(T label, Object? value) => DatedLabel<int, T>(label, 3).castToDate(value);

@neverInline
Object? Function() closureOfInlinedMethodOfGenericClass(Labeled<Object?> labeled) => labeled.inlinedClosureReturningClassType();

@neverInline
Iterable<Object?> Function(Iterable<Object?>) tearOffInGenericClass(Labeled<Object?> labeled) => labeled.classTypeArgumentPassedOn;

@neverInline
Labeled<String?> withoutLabel() => Labeled(null);

@neverInline
bool readOfGenericField(Labeled<String> labeled) => labeled.label.length > 5;

@neverInline
double genericClassWithBound(int value) => NumberBox(value).half();

class Pet {
  @neverInline
  String chase(covariant Pet other) => 'chases a pet';
}

class Cat extends Pet {
  final String name;

  Cat(this.name);

  @override
  @neverInline
  String chase(Cat other) => '$name chases ${other.name}';
}

@neverInline
String covariantParameter(Cat cat, Cat other) => cat.chase(other);

@neverInline
bool isCheck(Object value) => value is String;

@neverInline
bool isNotCheck(Object value) => value is! int;

@neverInline
bool isCheckOfClass(Shape shape) => shape is Circle;

class Medium {
  String get icon => 'file';
}

class Photo extends Medium {
  @override
  String get icon => 'image';
}

class Panorama extends Photo {
  @override
  String get icon => 'wide image';
}

@neverInline
List<Medium> mediaOfEachClass() => [Medium(), Photo(), Panorama()];

@neverInline
String shortMethodsOfSubclasses(Medium medium) => medium.icon;

@neverInline
bool isCheckOfGeneric(Object value) => value is List<String>;

@neverInline
bool isCheckOfListOfInt(Object value) => value is List<int>;

@neverInline
bool isCheckOfTypeArgument<T>(Object? value) => value is T;

@neverInline
Type typeParameterAsValue<T>() => T;

@neverInline
List<T> addToListOfTypeArgument<T>(Object? first, Object? second) => <T>[]..add(first as T)..add(second as T);

@neverInline
String asCast(Object value) => value as String;

@neverInline
Square asCastOfClass(Shape shape) => shape as Square;

@neverInline
Object squareOrSide(bool isSquare, double side) => isSquare ? Square(side) : side;

@neverInline
double perimeter(Square square) => square.side * 4;

@neverInline
double perimeterAfterCast(bool isSquare, double side) => perimeter(squareOrSide(isSquare, side) as Square);

@neverInline
bool isHttpError(Object? error) => error is HttpException;

@neverInline
bool isCheckOfException(Object? error) => error is Exception;

@neverInline
bool isCheckOfNullableException(Object? error) => error is Exception?;

@neverInline
bool isCheckOfError(Object? error) => error is Error;

@neverInline
bool isCheckOfNullableError(Object? error) => error is Error?;

/// Creates the objects that the features above receive, as the compiler would otherwise conclude that they can't exist.
@entryPoint
List<Object> createTypeSystemArguments() => [Success(''), Failure(''), Cat(''), Box(''), Labeled(''), LabelReader(LabelCheck('')), SavedPreferences({})];

@entryPoint
void exerciseTypeSystem() {
  use(abstractMethodCall(unknown()));
  use(abstractMethodWithDifferentOverrides(unknown())(unknown()));
  use(callWithOptionalParameterOfOverride(unknown(), unknown(), unknown()));
  use(portOfServer(WebServer(), unknown()));
  use(portOfServer(ConfiguredServer(unknown()), unknown()));
  use(areaOfTwoCopies(unknown(), unknown()));
  use(areaCalledTwice(unknown(), unknown()));
  use(Square(unknown()).prismVolume(unknown()));
  use(inheritedMethodCall(unknown()));
  use(methodCallOnResult(unknown()));
  use(constantWithZeroDouble(unknown(), unknown()));
  use(subclasses(unknown()));
  use(interfaceGetter(unknown()));
  use(implementsInterface(unknown()));
  use(computeThroughInterface(unknown()));
  use(hiddenAfterCast(unknown()));
  use(interfaceMethodWithOneImplementation(unknown()));
  use(getterOfSdkMixin(unknown())(AlbumPath(unknown())));
  use(getterOfSdkInterface(unknown())(unknown()));
  use(mixinMethod(unknown()));
  use(mixinOnMixin(unknown()));
  use(mixinOfTwoClasses(unknown()));
  use(ActiveTransfer(unknown()));
  use(BatchTransfer(unknown()));
  use(getterCalledByTwoMixins(unknown()));
  use(extensionGetter());
  use(secondExtensionGetter());
  use(extensionGetterOnInt(unknown()));
  use(extensionGetterOnDouble(unknown()));
  storageFolder = unknown();
  use(extensionGetterIgnoringReceiver());
  use(staticFieldOfExtension(unknown()));
  use(extensionMethodOnInt(unknown()));
  use(extensionOnListOfInt(unknown()));
  use(genericExtension(unknown()));
  use(genericExtensionGetter(unknown()));
  use(extensionType(unknown()));
  use(sealedClassSwitch(unknown()));
  use(Success(unknown()).fieldOfSubclass());
  use(Failure(unknown()).fieldOfSubclass());
  use(finalClass(unknown()));
  use(baseClassOverride());
  use(genericClass(unknown()));
  use(unknown<Box<int>>().valueAfter(unknown()));
  use(unknown<Box<int>>().listAfter(unknown()));
  use(withoutLabel());
  use(readOfGenericField(unknown()));
  use(unknown<Labeled<String>>().isLabelOrFuture(unknown()));
  use(unknown<Labeled<String>>().classTypeArgumentPassedOn(unknown()));
  use(unknown<Labeled<String>>().classTypeArgumentInListTypePassedOn(unknown()));
  use(unknown<Labeled<String>>().describeWithType());
  use(unknown<Labeled<String>>().withLabel(unknown()));
  use(unknown<Labeled<String>>().withLabels(unknown()));
  use(unknown<Labeled<String>>().closureReturningClassType());
  use(LabeledList<String>(unknown()).closureOfInlinedSuperclassMethod());
  use(LabeledList<String>(unknown()).twoCopiesByInlinedSuperclassMethod());
  use(LabeledList<String>(unknown()).castByInlinedSuperclassMethod(unknown()));
  use(LabelPair<String, int>(unknown(), unknown()).checkOfFirst().isLabel);
  use(closureOfInlinedMethodOfGenericClass(unknown()));
  use(tearOffInGenericClass(unknown()));
  use(copyWithTypeArgumentOfObject(unknown()));
  use(copyWithNullableTypeArgumentOfObject(unknown()));
  use(listWithTypeArgumentOfObject(unknown()));
  use(addToNewListWithTypeArgumentOfObject(unknown()));
  use(DatedLabel<int, String>.withoutDate(unknown()));
  use(DatedLabel<String, int>.withoutDate(unknown()));
  use(castToTypeArgumentOfObject(unknown(), unknown()));
  use(castToFunctionTakingTypeArgumentOfObject(unknown(), unknown()));
  use(castToTypeArgumentOfNewObject<int>(unknown(), unknown()));
  use(castToTypeArgumentOfNewObject<String>(unknown(), unknown()));
  use(genericClassWithBound(unknown()));
  use(covariantParameter(unknown(), unknown()));
  use(isCheck(unknown()));
  use(isNotCheck(unknown()));
  use(mediaOfEachClass());
  use(shortMethodsOfSubclasses(unknown()));
  use(isCheckOfClass(unknown()));
  use(isCheckOfGeneric(unknown()));
  use(isCheckOfListOfInt(unknown()));
  use(isCheckOfTypeArgument<String>(unknown()));
  use(isCheckOfTypeArgument<int>(unknown()));
  use(typeParameterAsValue<String>());
  use(typeParameterAsValue<int>());
  use(addToListOfTypeArgument<String>(unknown(), unknown()));
  use(addToListOfTypeArgument<int>(unknown(), unknown()));
  use(asCast(unknown()));
  use(asCastOfClass(unknown()));
  use(squareOrSide(unknown(), unknown()));
  use(perimeter(unknown()));
  use(perimeterAfterCast(unknown(), unknown()));
  use(isHttpError(unknown()));
  use(isCheckOfException(unknown()));
  use(isCheckOfNullableException(unknown()));
  use(isCheckOfError(unknown()));
  use(isCheckOfNullableError(unknown()));
}
