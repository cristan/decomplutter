import 'package:testapp/features/support.dart';

/// Keeps the compiler from working out the result,
/// as the decompiled test would then only compare that result with itself.
@neverInline
T hiddenFromCompiler<T>(T value) {
  setUnknownValues([value]);
  return unknown();
}
