# Decomplutter
[![Unit tests](https://github.com/cristan/decomplutter/actions/workflows/unit-tests.yml/badge.svg)](https://github.com/cristan/decomplutter/actions/workflows/unit-tests.yml)

Turns Flutter apps for Android (arm64) back into Dart. Obfuscated ones too: you lose names, not logic.

A function of LocalSend:
```dart
Future<Uint8List> convertBmpToPng(Uint8List bmp) async {
  final pngImage =
      await (Command()
            ..decodeBmp(bmp)
            ..encodePng())
          .getBytesThread();

  if (pngImage == null) {
    throw Exception('Failed to convert BMP to PNG');
  }

  return pngImage;
}
```

The same function, decompiled from its APK:
```dart
// 0x9c bytes at 0xbe34ac
Future<Uint8List> convertBmpToPng([dynamic arg0]) async {
  final newCommand = Command(field_14: true);
  newCommand.decodeBmp(arg0);
  newCommand.encodePng();
  final getBytesThreadResult = await newCommand.getBytesThread();
  if (getBytesThreadResult != null) {
    return getBytesThreadResult;
  }
  throw Exception("Failed to convert BMP to PNG");
}
```

## Accurate, runnable Dart
No pseudocode. We only write Dart when we're certain it's correct. A method that can't be fully decompiled yet throws an error. The comment above it shows the Dart we do have, with assembly for the rest, so you (or more likely your LLM) can still work out everything the app does.

The proof: we compile a test app together with its unit tests, decompile all of it, run the decompiled tests on the decompiled code, and the tests pass 🤯 GitHub does this on every push.

Found Dart that's wrong? That's a bug, please open an issue.

<!-- MarkdownTOC -->

- [Setup](#setup)
	- [macOS 13+](#macos-13)
	- [Debian 13+ and Ubuntu 24.04+](#debian-13-and-ubuntu-2404)
	- [Windows](#windows)
- [Usage](#usage)
- [Update](#update)
- [Output files](#output-files)
- [Directories](#directories)
- [Frida](#frida)
- [Troubleshooting](#troubleshooting)
- [Development](#development)
	- [Generating Visual Studio Solution](#generating-visual-studio-solution)

<!-- /MarkdownTOC -->


## Setup

### macOS 13+
```
brew install cmake ninja icu4c
pip3 install pyelftools requests
```
On macOS 13, also run `brew install llvm@16`.

### Debian 13+ and Ubuntu 24.04+
```
sudo apt install git cmake ninja-build build-essential libicu-dev python3-pyelftools python3-requests
```

### Windows
```
winget install Git.Git Python.Python.3.13
winget install Microsoft.VisualStudio.BuildTools --override "--passive --wait --add Microsoft.VisualStudio.Workload.VCTools --includeRecommended"
```
Always run decomplutter in the "x64 Native Tools Command Prompt" from the start menu. The first time, run these there, in decomplutter's folder:
```
pip install pyelftools requests
python scripts\init_env_win.py
```

## Usage
Run against an apk file:
```
python3 blutter.py path/to/app.apk out_dir
```
Or against a directory that contains both libapp.so and libflutter.so, such as the "lib/arm64-v8a" directory extracted from an apk:
```
python3 blutter.py path/to/app/lib/arm64-v8a out_dir
```
The blutter.py will automatically detect the Dart version from the flutter engine and call executable of blutter to get the information from libapp.so.

If the blutter executable for required Dart version does not exists, the script will automatically checkout Dart source code and compiling it.

For an app that isn't obfuscated, it also downloads the source of the app's Flutter version from GitHub (about 25 MB, once per version). When that fails, dart/ has names such as `field_c` where Flutter's source has the real one.

## Update
After a ```git pull``` that changes the C++ source, blutter.py rebuilds the executable by itself, because that source is then newer than the executable.
The ```--rebuild``` option forces a rebuild, for example after a change to blutter.py's build settings:
```
python3 blutter.py path/to/app/lib/arm64-v8a out_dir --rebuild
```

## Output files
- **dart/\*** the app's libraries as Dart files; what isn't decompiled yet is there as comments
- **blutter_frida.js** the frida script template for the target application
- **ida_script/\*** a script for IDA that names the app's functions, and a header with the Dart thread and object pool structs it adds


## Directories
- **bin** contains blutter executables for each Dart version in "blutter_dartvm\<ver\>\_\<os\>\_\<arch\>" format
- **blutter** contains source code. need building against Dart VM library
- **build** contains building projects which can be deleted after finishing the build process
- **dartsdk** contains checkout of Dart Runtime and the source of Flutter which can be deleted after finishing the build process
- **external** contains 3rd party libraries for Windows only
- **packages** contains the static libraries of Dart Runtime and the lists of the classes of Flutter and the Dart SDK
- **scripts** contains python scripts for getting/building Dart

## Frida
decomplutter also generates `blutter_frida.js`, a [Frida](https://frida.re) script for your app. It gives you live updates of what the app passes to its functions while it runs.

1. Choose the functions at the top of `blutter_frida.js`. There are examples in it.
2. Start the app with the script:
   ```
   frida -U -f <package name> -l blutter_frida.js
   ```

## Troubleshooting
If you get errors during compiling / initial run make sure you pay attention to the Environment setup in detail, have the deps installed, and for example on Windows are running the script from the Developer Powershell VS instance otherwise you won't have the required items in your path.

## Development

### Generating Visual Studio Solution
I use Visual Studio to delevlop Blutter on Windows. ```--vs-sln``` options can be used to generate a Visual Studio solution.
```
python blutter.py path\to\lib\arm64-v8a build\vs --vs-sln
```
