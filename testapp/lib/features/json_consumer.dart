import 'json.dart' show GeneratedJsonFixture;
import 'support.dart';

/// Exercises a public factory from a distinct Dart library.
///
/// The AOT compiler may inline this factory to its private generated helper.
/// Decomplutter must then either restore the public boundary or leave the
/// function unresolved, never emit an inaccessible private symbol here.
@entryPoint
@neverInline
GeneratedJsonFixture generatedJsonFromOtherLibrary(Map<String, dynamic> json) =>
    GeneratedJsonFixture.fromJson(json);
