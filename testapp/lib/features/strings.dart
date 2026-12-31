import 'dart:convert';
import 'dart:io';

import 'functions.dart' as functions;
import 'support.dart';

@neverInline
String stringLiteral() => 'Hello, world!';

@neverInline
String fromCharCodes(List<int> values) => String.fromCharCodes(values, 0, null);

@neverInline
String interpolateString(String name) => 'Hello, $name!';

@neverInline
String interpolateInt(int count) => '$count items';

@neverInline
String interpolateDouble(double price) => 'Price: $price';

@neverInline
String interpolateBool(bool enabled) => 'Enabled: $enabled';

@neverInline
String interpolateNullable(String? name) => 'Name: $name';

@neverInline
String interpolateObject(Object value) => 'Value: $value';

@neverInline
String interpolateExpression(int a, int b) => '$a + $b = ${a + b}';

@neverInline
String interpolateMethodCall(String name) => 'Upper: ${name.toUpperCase()}';

@neverInline
String concatenation(String a, String b) => a + b;

@neverInline
String multilineString() => '''
First line
Second line''';

@neverInline
String rawString() => r'C:\Users\$name';

@neverInline
String escapedCharacters() => 'Tab:\t Newline:\n Quote:\' Dollar:\$';

@neverInline
String unicodeString() => 'Café ☕ 日本';

@neverInline
int stringLength(String text) => text.length;

@neverInline
bool stringIsEmpty(String text) => text.isEmpty;

@neverInline
bool stringEquals(String a, String b) => a == b;

@neverInline
bool equalsNullCharacter(String data) => data == '\u0000';

@neverInline
int stringCompareTo(String a, String b) => a.compareTo(b);

@neverInline
String substring(String text) => text.substring(1, 3);

@neverInline
int indexOf(String text, String part) => text.indexOf(part);

@neverInline
bool stringContains(String text, String part) => text.contains(part);

@neverInline
bool startsWith(String text) => text.startsWith('http');

@neverInline
List<String> split(String text) => text.split(',');

@neverInline
String trim(String text) => text.trim();

@neverInline
String toUpperCase(String text) => text.toUpperCase();

@neverInline
String replaceAll(String text) => text.replaceAll(' ', '_');

@neverInline
String padLeft(int number) => number.toString().padLeft(3, '0');

@neverInline
String repeat(String text, int times) => text * times;

@neverInline
int codeUnitAt(String text) => text.codeUnitAt(0);

@neverInline
bool startsWithBullet(String text) {
  switch (text.codeUnitAt(0)) {
    case 0x2a:
    case 0x2022:
      return true;
  }
  return false;
}

@neverInline
String fromCharCode(int code) => String.fromCharCode(code);

@neverInline
String stringBuffer(List<String> words) {
  final buffer = StringBuffer();
  for (final word in words) {
    buffer.write(word);
    buffer.write(' ');
  }
  return buffer.toString();
}

@neverInline
String joinList(List<String> words) => words.join(', ');

@neverInline
bool regExpMatch(String text) => RegExp(r'^\d+$').hasMatch(text);

@neverInline
String? uriQueryParameter(String url) => Uri.parse(url).queryParameters['page'];

@neverInline
Uri uriWithQuery(String host, String search) => Uri.https(host, '/api/search', {'q': search});

@neverInline
String encodeComponent(String text) => Uri.encodeComponent(text);

@neverInline
String? regExpGroup(String text) => RegExp(r'(\w+)@(\w+)\.com').firstMatch(text)?.group(2);

@neverInline
List<int> utf8Encode(String text) => utf8.encode(text);

@neverInline
List<int> decompressGzip(List<int> bytes) => ZLibDecoder(gzip: true).convert(bytes);

@neverInline
String base64Encoding(List<int> bytes) => base64Encode(bytes);

@neverInline
String prependSpace(String text, int width) => '${' ' * width}$text';

@neverInline
String callWithValueOrFallback(String text, int? width) => prependSpace(text, width ?? 0);

@neverInline
bool isGatewayAddress(String address) => address.endsWith('.1');

final _upperCaseLetters = RegExp(r'^[A-Z]+$');

@neverInline
bool hasFileExtension(String fileName, String extension) => fileName.endsWith(extension);

@neverInline
bool endsWithAccent(String text) => text.endsWith('é');

@neverInline
bool hasShoutedWord(List<String> words) {
  for (var index = 0; index < words.length; index++) {
    if (_upperCaseLetters.hasMatch(words[index])) return true;
  }
  return false;
}

@neverInline
int hiddenFileCount(List<String> names) {
  var count = 0;
  for (var index = 0; index < names.length; index++) {
    if (names[index].startsWith('.')) count++;
  }
  return count;
}

@neverInline
String exclaim(String text) => functions.exclaim('$text?');

class Squarer {
  @neverInline
  int square(int value) => functions.square(value) + 1;

  @neverInline
  String shoutedSquare(int value) => exclaim('${square(value)}');
}

@entryPoint
void exerciseStrings() {
  use(Squarer().shoutedSquare(unknown()));
  use(callWithValueOrFallback(unknown(), unknown()));
  use(stringLiteral());
  use(fromCharCodes(unknown()));
  use(interpolateString(unknown()));
  use(interpolateInt(unknown()));
  use(interpolateDouble(unknown()));
  use(interpolateBool(unknown()));
  use(interpolateNullable(unknown()));
  use(interpolateObject(unknown()));
  use(interpolateExpression(unknown(), unknown()));
  use(interpolateMethodCall(unknown()));
  use(concatenation(unknown(), unknown()));
  use(multilineString());
  use(rawString());
  use(escapedCharacters());
  use(unicodeString());
  use(stringLength(unknown()));
  use(stringIsEmpty(unknown()));
  use(stringEquals(unknown(), unknown()));
  use(equalsNullCharacter(unknown()));
  use(stringCompareTo(unknown(), unknown()));
  use(substring(unknown()));
  use(indexOf(unknown(), unknown()));
  use(stringContains(unknown(), unknown()));
  use(startsWith(unknown()));
  use(split(unknown()));
  use(trim(unknown()));
  use(toUpperCase(unknown()));
  use(replaceAll(unknown()));
  use(padLeft(unknown()));
  use(repeat(unknown(), unknown()));
  use(codeUnitAt(unknown()));
  use(startsWithBullet(unknown()));
  use(fromCharCode(unknown()));
  use(stringBuffer(unknown()));
  use(joinList(unknown()));
  use(regExpMatch(unknown()));
  use(isGatewayAddress(unknown()));
  use(hasFileExtension(unknown(), unknown()));
  use(endsWithAccent(unknown()));
  use(hasShoutedWord(unknown()));
  use(hiddenFileCount(unknown()));
  use(uriQueryParameter(unknown()));
  use(uriWithQuery(unknown(), unknown()));
  use(encodeComponent(unknown()));
  use(regExpGroup(unknown()));
  use(utf8Encode(unknown()));
  use(decompressGzip(unknown()));
  use(base64Encoding(unknown()));
}
