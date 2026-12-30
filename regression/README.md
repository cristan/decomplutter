# Regression check

Shows what a change to decomplutter does to the decompiled Dart of a few apps:

```
regression/regression.sh <checkout> <apps folder> [commit]
```

It decompiles each app with the last commit of the checkout and with its uncommitted changes, and compares the two.
To compare with an earlier commit instead of the last one, such as the one a branch started from, pass it as `[commit]`.
The checkout can be another one than the script is in, such as a worktree.

For each app it prints:
- how many lines of Dart changed, and the file that has the differences
- how many errors the Dart analyzer finds in the output, before and after, and which kinds changed
- how many functions the output names after their address or calls directly in assembly without having their code, and which of those are new,
  except assembly calls that name a function of the Dart SDK or Flutter. It doesn't see calls through the dispatch table
- for the test app, the features whose status changed, such as from assembly to Dart
- for the test app, the features that behave differently from their source when both run with the same inputs

Different behavior means that the decompiled Dart is wrong, or that the app has lost something it needs, such as the name of a field.
A feature that returns the current time differs too.

To list the status of every feature, and what running each one gave:

```
regression/feature-report.py testapp/lib/features <output folder of the test app>/dart
regression/run-features.py testapp/lib/features <output folder of the test app>/dart --all
```

## Apps

The apps folder is a folder of your own outside this repository. The script skips the apps that it doesn't have.
To start with only the test app:

```
testapp/build_apks.sh <apps folder>/testapp
python3 blutter.py <apps folder>/testapp/testapp.apk <output folder>
```

The second command builds the library for the Dart version of that app, which the script expects to exist.
Do the same with one app of each other Dart version.

The other apps are LocalSend and Aves, in the versions in their file names. The obfuscated ones were built from source with
`flutter build apk --obfuscate --split-debug-info=<folder>`.

The decompiled Dart and the files with the differences go to `.regression` in the apps folder.

The script needs Dart, `rsync`, `shasum`, and `flock` or `lockf`. It is only tested on macOS.
