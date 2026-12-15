#!/usr/bin/env bash
# Runs the split walk test on the Mac (framework/tests/java_app_run.py) as Minato starts a split set: builds apk-run
# and apk-convert for macOS into build/native/macos-app, app_process with libandroid_runtime.so (incremental),
# framework.jar, the app (tools/build-java-test-app.sh) and its set (tools/build-split-walk.sh) every time, so it never
# tests an old binary; then starts split-walk-test from the set's base.apk with --split for each split that Android 15
# installed for it on the emulator (the splitNames line of fixtures/expected/split-walk-test.logcat, which
# APK_SET=build/split-walk/split-walk.apks tools/android-reference.sh --app split-walk-test made), and compares its
# log with Android 15's: the set's ApplicationInfo fields, its class loader's class path and native library
# directories, which of the set's APKs /proc/self/maps lists, the names its own library goes by and where the app's
# libraries stand in the module list. The lines of split-walk-test-device (counts, the module list's order, each
# file's mappings) are shown beside Android's in build/android-reference/split-walk-test-device.logcat.
# Needs tools/build-art.sh, tools/build-bionic.sh, tools/build-hwui.sh and tools/build-framework-res.sh first.
# Usage: tools/split-walk-check.sh
set -euo pipefail
cd "$(dirname "$0")/.."

skipped=$(python3 graphics/tests/hwui_ready.py build/hwui/lib build/bionic/system)
if [[ -n "$skipped" ]]; then echo "$skipped"; exit 0; fi

NATIVE=build/native/macos-app
cmake --preset macos -B "$NATIVE" >/dev/null
cmake --build "$NATIVE" --target apk-run apk-convert >/dev/null
tools/build-framework-native.sh >/dev/null
tools/build-framework.sh >/dev/null

app=split-walk-test
package=io.github.kisame76.minato.test.splitwalk
expected=fixtures/expected/$app.logcat
tools/build-java-test-app.sh "$app" >/dev/null
tools/build-split-walk.sh >/dev/null
names=$(sed -n "s/^I\/$app: splitNames: //p" "$expected")
if [[ -z "$names" || "$names" == null ]]; then
  echo "split-walk-check: $expected names no splits" >&2
  exit 1
fi
# known gap: the system's part of the library path. Android 15 lists /system/lib64 and /system_ext/lib64 there, the
# folders of the linker's default namespace (java.library.path), which DexPathList keeps only as folders that exist;
# the runtime gives neither the property nor the folders yet. These lines (of the folder lines, only these two
# folders') are left out of both logs (java_app_run.py --gap) until both are in; the app still logs them.
known_gap=("system library path: " "java.library.path: " "folder /system/lib64: " "folder /system_ext/lib64: ")
gaps=()
for line in "${known_gap[@]}"; do gaps+=(--gap "$line"); done
splits=()
IFS=', ' read -r -a chosen <<<"$names"
for name in "${chosen[@]}"; do
  file=build/split-walk/set/split_$name.apk
  if [[ ! -f "$file" ]]; then
    echo "split-walk-check: Android installed $name, and the set has no $file" >&2
    exit 1
  fi
  splits+=(--split "$file")
done
python3 framework/tests/java_app_run.py "${gaps[@]}" "${splits[@]}" "$app" "$package" "$package.SplitWalkApplication" \
  build/art build/bionic/lib build/bionic/system build/hwui/lib build/sources/icu/icu4c/source/stubdata/icudt75l.dat \
  "$NATIVE/importer/converter/apk-convert" "$NATIVE/runtime/apk-run" "build/$app-check" \
  build/framework-native/app_process64 build/framework/framework.jar build/framework-res/framework-res \
  build/split-walk/set/base.apk "$expected"
