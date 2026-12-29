import 'dart:typed_data';

/// Compiler fixture for a leaf-runtime call with a constant byte-count argument.
@pragma('vm:never-inline')
int leafRuntimeImmediateCopyProbe(int seed) {
  final source = Uint8List(1024);
  source[0] = seed;
  final destination = Uint8List(1024);
  destination.setRange(0, 1024, source);
  return destination[0];
}
