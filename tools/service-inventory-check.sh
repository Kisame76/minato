#!/usr/bin/env bash
# Runs service-inventory-test on the Mac (framework/tests/java_app_run.py): getSystemService(name) for each of the 88
# public Context.*_SERVICE constants of Android 15, logging the class of the answer or null. It builds apk-run and
# apk-convert for macOS into build/native/macos-app, and app_process with libandroid_runtime.so (incremental),
# framework.jar and service-inventory-test every time, so it never tests an old binary; then starts the app through
# app_process and compares its log with Android 15's on apk-runner-35-bare, the emulator without the hardware Minato
# reports as absent (fixtures/expected/service-inventory-test.logcat, from tools/android-reference.sh --app
# service-inventory-test). Health Connect is a deliberate deviation: Minato reports it as absent, null, as on hardware
# that Health Connect does not support, so its line is left out of the comparison (--gap) and must be there (--once).
# Needs tools/build-art.sh, tools/build-bionic.sh, tools/build-hwui.sh and tools/build-framework-res.sh first.
# Usage: tools/service-inventory-check.sh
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
tools/build-java-test-app.sh service-inventory-test >/dev/null

python3 framework/tests/java_app_run.py --gap "service HEALTHCONNECT_SERVICE: " \
  --once "I/service-inventory-test: service HEALTHCONNECT_SERVICE: null" \
  service-inventory-test io.github.kisame76.minato.test.serviceinventory \
  io.github.kisame76.minato.test.serviceinventory.ServiceInventoryApplication build/art build/bionic/lib \
  build/bionic/system build/hwui/lib build/sources/icu/icu4c/source/stubdata/icudt75l.dat \
  "$NATIVE/importer/converter/apk-convert" "$NATIVE/runtime/apk-run" build/service-inventory-check \
  build/framework-native/app_process64 build/framework/framework.jar build/framework-res/framework-res \
  build/service-inventory-test/service-inventory-test.apk fixtures/expected/service-inventory-test.logcat
