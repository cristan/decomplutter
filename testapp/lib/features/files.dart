import 'dart:io';

import 'support.dart';

@neverInline
bool fileExists(String path) => File(path).existsSync();

// The compiler inlines `File(path)` in fileExists only when something else calls that constructor too.
@neverInline
bool folderHasPubspec(String path) => File('$path/pubspec.yaml').existsSync();

// `Platform.resolvedExecutable` is a static late field that isolates share.
@neverInline
String executablePath() => Platform.resolvedExecutable;

@entryPoint
void exerciseFiles() {
  use(fileExists(unknown()));
  use(folderHasPubspec(unknown()));
  use(executablePath());
}
