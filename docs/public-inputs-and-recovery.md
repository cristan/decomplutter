# Public input and recovery interfaces

This repository accepts Android ELF and iOS Mach-O Flutter inputs through the
public Python input helpers. They validate architecture, slice bounds,
encryption state, snapshot symbols, and split-APK or framework provenance
before native analysis starts.

## Input helpers

- `apk_input.py` extracts matching `libapp.so` and `libflutter.so` members from
  an APK or split APK set and records their source entries.
- `macho_input.py` validates arm64 Mach-O images, framework pairing, FAT slices,
  encryption markers, and embedded Dart snapshot locations.
- `extract_dart_info.py` reads snapshot metadata from Android ELF and iOS
  Mach-O layouts.

The helpers fail closed on conflicting, missing, encrypted, or malformed input.
They do not perform decompilation, runtime execution, device validation, or
package acceptance.

## Recovery evidence

The native emitter writes `aot_function_facts.json` beside generated Dart code.
The file records retained-function ranges, source origin, signature state, body
state, and emitted-file location. `ExternalApiMapping.h` parses an explicit,
version-bound mapping sidecar and never selects an unresolved target by name.

## Tests

Run the public suite with `python3 -m pytest -q`. Standalone C++20 harnesses
cover Mach-O parsing, dispatch diagnostics, and external API mapping. Tests use
synthetic inputs and do not require private application data.
