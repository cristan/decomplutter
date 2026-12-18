#!/bin/bash
# usage: build_apks.sh <output dir>
# Builds the test app as a plain, an obfuscated and a split-debug-info release APK for arm64, into <output dir>.
set -eu
outputDir=$(mkdir -p "$1" && cd "$1" && pwd)
rm -f "$outputDir"/*.apk
cd "$(dirname "$0")"
debugInfo=$(mktemp -d)
trap 'rm -rf "$debugInfo"' EXIT

build() {
	local name=$1
	shift
	flutter build apk --release --target-platform android-arm64 "$@"
	cp build/app/outputs/flutter-apk/app-release.apk "$outputDir/$name.apk"
}

build testapp
build testapp-obfuscated --obfuscate --split-debug-info="$debugInfo"
build testapp-split-debug-info --split-debug-info="$debugInfo"
