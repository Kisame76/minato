#!/usr/bin/env bash
# Runs the test of an app's own /proc/self/map_files on the Mac (framework/tests/java_app_run.py): builds apk-run and
# apk-convert for macOS into build/native/macos-app, and app_process with libandroid_runtime.so (incremental),
# framework.jar (about 10 s) and map-files-test (seconds) every time, so it never tests an old binary; then starts it
# through app_process and compares its log with Android 15's, fixtures/expected/map-files-test.logcat
# (tools/android-reference.sh --app map-files-test): the folder by lstat, stat, access and open, its list against
# /proc/self/maps, and lstat, readlink, stat and open of libc.so's link and of names that are no link.
# Needs tools/build-art.sh, tools/build-bionic.sh, tools/build-hwui.sh and tools/build-framework-res.sh first.
# Usage: tools/map-files-check.sh
set -euo pipefail
cd "$(dirname "$0")/.."

# Every app process registers hwui's natives and loads the fonts of bionic's /system (ADR-0043 test 2): shared
# builds, which this check does not make, so it stops while graphics/tests/hwui_ready.py says one is not ready.
skipped=$(python3 graphics/tests/hwui_ready.py build/hwui/lib build/bionic/system)
if [[ -n "$skipped" ]]; then echo "$skipped"; exit 0; fi

NATIVE=build/native/macos-app
cmake --preset macos -B "$NATIVE" >/dev/null
cmake --build "$NATIVE" --target apk-run apk-convert >/dev/null
tools/build-framework-native.sh >/dev/null
tools/build-framework.sh >/dev/null
tools/build-java-test-app.sh map-files-test >/dev/null

python3 framework/tests/java_app_run.py map-files-test io.github.kisame76.minato.test.mapfiles \
  io.github.kisame76.minato.test.mapfiles.MapFilesApplication build/art build/bionic/lib \
  build/bionic/system build/hwui/lib build/sources/icu/icu4c/source/stubdata/icudt75l.dat \
  "$NATIVE/importer/converter/apk-convert" "$NATIVE/runtime/apk-run" build/map-files-check \
  build/framework-native/app_process64 build/framework/framework.jar build/framework-res/framework-res \
  build/map-files-test/map-files-test.apk fixtures/expected/map-files-test.logcat
