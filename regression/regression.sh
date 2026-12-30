#!/bin/bash
# Compares the dart/ output and its analyzer errors of the given commit, or else the checkout's HEAD (before),
# with those of its working tree (after), for the apps below that the apps folder has.
# It also counts the functions that missing-code.py lists, and on macOS the CPU instructions that decompiling took.
# For the test app, it also lists the features whose status in dart/ changed, those that behave differently from their source, and which of those didn't before,
# and runs its unit tests on the decompiled code, before and after.
# It works on a copy of the decompiler's source, so that can be edited while it runs.
# It keeps the output of that commit and of the working tree until their source changes or the app's APK is rebuilt.
# Committing exactly what it last ran on makes that "after" the next "before".
set -u
: "${2:?usage: regression.sh <checkout> <apps folder> [commit]}"
dart --version > /dev/null || exit 1
checkout=$(cd "$1" && pwd)
export appsDir=$(cd "$2" && pwd)
export workDir=$appsDir/.regression/$(basename "$checkout")
export buildsDir=$checkout/build/regression
mkdir -p "$workDir/outputs" "$workDir/comparison" "$buildsDir/after-checkout" "$workDir"/analyzed/{before,after}
[ -n "${REGRESSION_LOCKED:-}" ] || REGRESSION_LOCKED=1 exec $(command -v flock || echo lockf -k) "$buildsDir/lock" "$0" "$checkout" "$appsDir" "${@:3}"
mainCheckout=$(dirname "$(git -C "$checkout" rev-parse --path-format=absolute --git-common-dir)")
base=$(git -C "$checkout" rev-parse --verify "${3:-HEAD}^{commit}") || exit 1

# Apps on one line need the same blutter executable. The first one builds it, then the others run at the same time.
appLines=(
	"localsend/LocalSend-1.18.1-android-arm64v8.apk localsend/LocalSend-1.18.1-obfuscated-arm64v8.apk"
	"testapp/testapp.apk aves/aves-1.15.14-obfuscated-arm64v8.apk testapp/testapp-obfuscated.apk testapp/testapp-split-debug-info.apk"
)
presentAppLines=()
for appLine in "${appLines[@]}"; do
	presentApks=
	for apk in $appLine; do
		if [ -f "$appsDir/$apk" ]; then presentApks+=" $apk"; else echo "skipped: $appsDir/$apk doesn't exist"; fi
	done
	[ -n "$presentApks" ] && presentAppLines+=("$presentApks")
done
[ ${#presentAppLines[@]} -gt 0 ] || exit 1

source_hash() { (cd "$1" && find blutter scripts ./*.py -type f | sort | xargs shasum | shasum | cut -c1-12); }

run_apps() {
	local side=$1 apk name output analyzed
	shift
	for apk in "$@"; do
		name=$(basename "$apk" .apk)
		output=$workDir/$side/$name
		[ "$output.errors" -nt "$appsDir/$apk" ] && continue
		rm -rf "$output" "$output.errors"
		if ! python3 "$buildsDir/$side-checkout/blutter.py" "$appsDir/$apk" "$output" > "$output.log" 2>&1; then
			echo "FAIL blutter on $name, see $output.log"
		elif [ "$workDir/before/$name.errors" -nt "$appsDir/$apk" ] && git diff --no-index --quiet -I'^[[:space:]]*//' "$workDir/before/$name/dart" "$output/dart"; then
			cp "$workDir/before/$name.errors" "$output.errors"
		else
			# `dart analyze` only reuses its cache for files at the same path,
			# and $output is in a new folder for each source version.
			analyzed=$workDir/analyzed/$side/$name
			rm -rf "$analyzed"
			cp -R "$output/dart" "$analyzed"
			# `dart analyze` is slow at reading the comments, which are mostly assembly.
			find "$analyzed" -name '*.dart' -print0 | xargs -0 perl -ni -e 'print unless m{^\s*//}'
			(cd "$analyzed" && dart analyze . 2>&1 | grep '^  error' | sed -E 's/^  error - [^ ]+:[0-9]+:[0-9]+ - //' | sort > "$output.errors.partial")
			mv "$output.errors.partial" "$output.errors"
		fi
	done
}
export -f run_apps

if [ ! -d "$buildsDir/before-checkout" ]; then
	git -C "$mainCheckout" worktree add --force --detach "$buildsDir/before-checkout" "$base" > /dev/null
fi
mkdir -p "$mainCheckout"/{packages,dartsdk}
for side in before after; do ln -sfn "$mainCheckout"/{packages,dartsdk} "$buildsDir/$side-checkout"; done
git -C "$buildsDir/before-checkout" checkout -q --detach "$base"
rsync -rl --checksum --delete --exclude .DS_Store --exclude __pycache__ --include /blutter --include /scripts --include '/*.py' --exclude '/*' "$checkout/" "$buildsDir/after-checkout"

for side in before after; do
	hash=$(source_hash "$buildsDir/$side-checkout")
	mkdir -p "$workDir/outputs/$hash"
	ln -sfn "outputs/$hash" "$workDir/$side"
done
find "$workDir/outputs" -mindepth 1 -maxdepth 1 ! -name "$(basename "$(readlink "$workDir/before")")" ! -name "$(basename "$(readlink "$workDir/after")")" -exec rm -rf {} +

sides=before
[ "$(readlink "$workDir/before")" = "$(readlink "$workDir/after")" ] || sides="before after"
for side in $sides; do printf "$side %s\n" "${presentAppLines[@]}"; done | xargs -P 2 -L 1 bash -c '
	run_apps "$1" "$2"
	for apk in "${@:3}"; do run_apps "$1" "$apk" & done
	wait' _

compare() {
	local name=$1
	local before=$workDir/before/$name after=$workDir/after/$name comparison=$workDir/comparison/$name
	echo "== $name"
	if [ ! -f "$before.errors" ] || [ ! -f "$after.errors" ]; then echo "not compared: blutter failed"; return; fi
	git diff --no-index "$before/dart" "$after/dart" > "$comparison.dart.diff"
	git diff --no-index --numstat "$before/dart" "$after/dart" | awk -v diffFile="$comparison.dart.diff" \
		'{added += $1; removed += $2} END {print "dart/: +" added+0 " -" removed+0 " lines in " NR " files" (NR ? ", see " diffFile : "")}'
	awk -F'^Executed | billion CPU instructions$' 'NF == 3 {instructions[FILENAME] = $2}
		END {if (instructions[ARGV[1]] && instructions[ARGV[2]]) printf "billion CPU instructions: %s -> %s (%+.1f%%)\n", instructions[ARGV[1]], instructions[ARGV[2]], 100 * (instructions[ARGV[2]] / instructions[ARGV[1]] - 1)}' "$before.log" "$after.log"
	diff <(uniq -c "$before.errors") <(uniq -c "$after.errors") > "$comparison.errors.diff"
	echo "analyzer errors: $(wc -l < "$before.errors" | tr -d ' ') -> $(wc -l < "$after.errors" | tr -d ' ')"
	if [ -s "$comparison.errors.diff" ]; then
		echo "error counts by message that changed (< before, > after), see $comparison.errors.diff:"
		grep '^[<>]' "$comparison.errors.diff" | head -20
	fi
	python3 "$(dirname "$0")/missing-code.py" "$before/dart" "$after/dart"
	if [[ $name == testapp* ]]; then
		local features
		features=$(python3 "$(dirname "$0")/feature-report.py" "$checkout/testapp/lib/features" "$after/dart" --compare "$before/dart")
		[ -n "$features" ] && printf 'features whose status changed:\n%s\n' "$features"
	fi
	if [ "$name" = testapp ]; then
		local side
		for side in before after; do
			python3 "$(dirname "$0")/run-features.py" "$checkout/testapp/lib/features" "$workDir/$side/$name/dart" > "$comparison.features-$side" 2>&1 &
		done
		wait
		echo "features that behave differently from their source:"
		cat "$comparison.features-after"
		features=$(awk -F: '/^  / {if (NR == FNR) isBefore[$1]; else if (!($1 in isBefore)) print $1}' "$comparison.features-before" "$comparison.features-after")
		[ -n "$features" ] && printf "those that didn't before:\n%s\n" "$features"
	fi
}
if [ -f "$appsDir/testapp/testapp.apk" ]; then
	python3 "$buildsDir/after-checkout/blutter.py" --no-analysis "$appsDir/testapp/testapp.apk" "$workDir/no-analysis" > "$workDir/no-analysis.log" 2>&1 ||
		echo "FAIL blutter --no-analysis on testapp, see $workDir/no-analysis.log" &
fi

# Aves's Flutter has a Dart version that blutter is already built for.
for side in $sides; do
	echo "== unit tests $side"
	PATH=$appsDir/aves/source/.flutter/bin:$PATH python3 "$(dirname "$0")/run-unit-tests.py" \
		"$checkout/testapp" "$buildsDir/$side-checkout" "$workDir/unit-tests-$side" 2> "$workDir/unit-tests-$side.log" ||
		echo "FAIL unit tests $side, see $workDir/unit-tests-$side.log and the code in $workDir/unit-tests-$side/lib"
done > "$workDir/comparison/unit-tests.summary" &

names=()
for apk in ${presentAppLines[*]}; do names+=("$(basename "$apk" .apk)"); done
for name in "${names[@]}"; do compare "$name" > "$workDir/comparison/$name.summary" & done
wait
for name in "${names[@]}" unit-tests; do cat "$workDir/comparison/$name.summary"; done
