#!/usr/bin/env bash
# Runs the test of the app threads' context class loader on the Mac (framework/tests/java_app_run.py): builds apk-run
# and apk-convert for macOS into build/native/macos-app, and app_process with libandroid_runtime.so (incremental),
# framework.jar (about 10 s) and context-loader-test (seconds) every time, so it never tests an old binary; then
# starts it through app_process and compares its log with Android 15's, fixtures/expected/context-loader-test.logcat
# (tools/android-reference.sh --app context-loader-test): in attachBaseContext, in onCreate and on a thread made
# there, whether the context class loader is the app's, loads an app class and finds an entry of the APK; then the app
# loader's parent (the boot class path's loader, as Android's ApplicationLoaders makes it).
# Needs tools/build-art.sh, tools/build-bionic.sh, tools/build-hwui.sh and tools/build-framework-res.sh first.
# Usage: tools/context-loader-check.sh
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
tools/build-java-test-app.sh context-loader-test >/dev/null

python3 framework/tests/java_app_run.py context-loader-test io.github.kisame76.minato.test.contextloader \
  io.github.kisame76.minato.test.contextloader.ContextLoaderApplication build/art build/bionic/lib \
  build/bionic/system build/hwui/lib build/sources/icu/icu4c/source/stubdata/icudt75l.dat \
  "$NATIVE/importer/converter/apk-convert" "$NATIVE/runtime/apk-run" build/context-loader-check \
  build/framework-native/app_process64 build/framework/framework.jar build/framework-res/framework-res \
  build/context-loader-test/context-loader-test.apk fixtures/expected/context-loader-test.logcat
