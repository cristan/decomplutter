import 'package:test/test.dart' hide startsWith;
import 'package:testapp/features/strings.dart';

void main() {
  test('builds a string from character codes', () {
    expect(fromCharCodes([72, 105]), 'Hi');
  });

  test('puts a value inside a text', () {
    expect(interpolateString('LocalSend'), 'Hello, LocalSend!');
  });

  test('replaces every space', () {
    expect(replaceAll('Save media to gallery'), 'Save_media_to_gallery');
  });

  test('puts commas between texts', () {
    expect(joinList(['Documents', 'Office Lens']), 'Documents, Office Lens');
  });

  test('tells whether a text starts with http', () {
    expect(startsWith('https://localsend.org'), true);
    expect(startsWith('content://com.android.externalstorage.documents/tree/primary%3ADocuments'), false);
  });

  test('uses the second capture group when the index is a small integer', () {
    expect(regExpGroup('first@example.com'), 'example');
    expect(regExpGroup('no match'), null);
  });

  test('unpacks compressed data', () {
    expect(decompressGzip([31, 139, 8, 0, 0, 0, 0, 0, 0, 3, 243, 201, 79, 78, 204, 9, 78, 205, 75, 1, 0, 142, 12, 85, 212, 9, 0, 0, 0]), utf8Encode('LocalSend'));
  });

  test('gives the number of the first character, also of a Japanese one', () {
    expect(codeUnitAt('LocalSend') == 76, true);
    expect(codeUnitAt('日本') == 26085, true);
  });

  test('gives the page in an address, or null when the address has none', () {
    expect(uriQueryParameter('https://api.github.com/repositories/578822531/releases?per_page=5&page=2'), '2');
    expect(uriQueryParameter('https://api.github.com/repos/localsend/localsend/releases?per_page=5'), null);
  });

  test('tells the null character from an empty text', () {
    expect(equalsNullCharacter('\u0000'), true);
    expect(equalsNullCharacter(''), false);
  });

  test('puts as many spaces before a text as asked, and none when no number is given', () {
    expect(callWithValueOrFallback('LocalSend', 3), '   LocalSend');
    expect(callWithValueOrFallback('LocalSend', null), 'LocalSend');
  });

  test('endsWith', () {
    expect(isGatewayAddress('192.168.1.1'), true);
    expect(isGatewayAddress('192.168.1.10'), false);
  });

  test('endsWith of a parameter', () {
    expect(hasFileExtension('LocalSend-1.18.1-android-arm64v8.apk', '.apk'), true);
    expect(hasFileExtension('LocalSend-1.18.1-android-arm64v8.apk', '.exe'), false);
  });

  test('endsWith of a character of two bytes', () {
    expect(endsWithAccent('Accepté'), true);
    expect(endsWithAccent('Accepter'), false);
  });

  test('hasMatch', () {
    expect(hasShoutedWord(['Documents', 'DCIM']), true);
    expect(hasShoutedWord(['Documents', 'Music']), false);
  });

  test('import prefix', () {
    expect(Squarer().shoutedSquare(3), '10?!');
  });

  test('startsWith', () {
    expect(hiddenFileCount(['.nomedia', 'Documents']) == 1, true);
  });
}
