# Test app

A catalog of the Dart that apps are made of, to decompile with blutter. Its source is what the decompiled Dart should come close to.

Each file in `lib/features` covers one area, such as math or closures, with a small function for each feature.
A feature that computes something takes its inputs as parameters, so that the compiler can't compute its result in advance.
Every feature is marked to never be inlined, so that it stays a function of its own.
Each area's file ends with an entry point that calls its features the way app code calls them:
directly, with values that the compiler can't know, and using every result.

To build the plain, obfuscated and split-debug-info APKs, run `build_apks.sh` with the folder to put them in.
