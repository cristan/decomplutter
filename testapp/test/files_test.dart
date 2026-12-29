import 'package:test/test.dart';
import 'package:testapp/features/files.dart';

void main() {
  test('tells whether a file exists', () {
    expect([fileExists('pubspec.yaml'), fileExists('DCIM')], [true, false]);
  });

  test('tells whether a folder is a Dart package', () {
    expect([folderHasPubspec('.'), folderHasPubspec('lib')], [true, false]);
  });

  test('read of a static field that isolates share', () {
    expect(fileExists(executablePath()), true);
  });
}
