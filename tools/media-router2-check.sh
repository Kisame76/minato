#!/usr/bin/env bash
# Runs media-router2-test on the Mac (framework/tests/java_app_run.py): MediaRouter2 as androidx.mediarouter's
# MediaRoute2Provider and Media3's suitable output checker ask it, on a phone with no route provider: the router, its
# callbacks, the system route beside AudioManager's built-in speaker and the legacy router's default route, the system
# controller, a transfer to a route nobody offers, the route listing preference, scans, and the instances for another
# app's routing that an app without the permission asks for. It builds apk-run and apk-convert for macOS into
# build/native/macos-app, and app_process with libandroid_runtime.so (incremental), framework.jar and
# media-router2-test every time, so it never tests an old binary; then starts the app through app_process and compares
# its log with Android 15's on apk-runner-35-bare (fixtures/expected/media-router2-test.logcat, from
# tools/android-reference.sh --app media-router2-test).
# Needs tools/build-art.sh, tools/build-bionic.sh, tools/build-hwui.sh and tools/build-framework-res.sh first.
# Usage: tools/media-router2-check.sh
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
tools/build-java-test-app.sh media-router2-test >/dev/null

python3 framework/tests/java_app_run.py media-router2-test io.github.kisame76.minato.test.mediarouter2 \
  io.github.kisame76.minato.test.mediarouter2.RouterApplication build/art build/bionic/lib \
  build/bionic/system build/hwui/lib build/sources/icu/icu4c/source/stubdata/icudt75l.dat \
  "$NATIVE/importer/converter/apk-convert" "$NATIVE/runtime/apk-run" build/media-router2-check \
  build/framework-native/app_process64 build/framework/framework.jar build/framework-res/framework-res \
  build/media-router2-test/media-router2-test.apk fixtures/expected/media-router2-test.logcat 1290x2796@3,en-US
