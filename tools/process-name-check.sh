#!/usr/bin/env bash
# Runs the test of the process's name on the Mac (framework/tests/java_app_run.py): builds apk-run and apk-convert for
# macOS into build/native/macos-app, and app_process with libandroid_runtime.so (incremental), framework.jar (about
# 10 s) and process-name-test (seconds) every time, so it never tests an old binary; then starts it through
# app_process and compares its log with Android 15's, fixtures/expected/process-name-test.logcat
# (tools/android-reference.sh --app process-name-test): an application whose android:process is ":named", its name
# as Application.getProcessName, Process.myProcessName, /proc/self/cmdline and /proc/self/status show it.
# Needs tools/build-art.sh, tools/build-bionic.sh, tools/build-hwui.sh and tools/build-framework-res.sh first.
# Usage: tools/process-name-check.sh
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
tools/build-java-test-app.sh process-name-test >/dev/null

python3 framework/tests/java_app_run.py process-name-test io.github.kisame76.minato.test.processname \
  io.github.kisame76.minato.test.processname.ProcessNameApplication build/art build/bionic/lib \
  build/bionic/system build/hwui/lib build/sources/icu/icu4c/source/stubdata/icudt75l.dat \
  "$NATIVE/importer/converter/apk-convert" "$NATIVE/runtime/apk-run" build/process-name-check \
  build/framework-native/app_process64 build/framework/framework.jar build/framework-res/framework-res \
  build/process-name-test/process-name-test.apk fixtures/expected/process-name-test.logcat
