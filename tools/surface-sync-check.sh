#!/usr/bin/env bash
# Runs the test of android.window.SurfaceSyncGroup on the Mac (framework/tests/java_app_run.py): builds apk-run and
# apk-convert for macOS into build/native/macos-app, and app_process with libandroid_runtime.so (incremental),
# framework.jar (about 10 s) and surface-sync-test (seconds) every time, so it never tests an old binary; then starts
# surface-sync-test through app_process and compares its log with Android 15's on apk-runner-35
# (fixtures/expected/surface-sync-test.logcat, from tools/android-reference.sh --app surface-sync-test): a group that
# adds the activity's window runs the runnable before add returns and the window's next frame draws its change, the
# add of no window gives false without running its runnable.
# Needs tools/build-art.sh, tools/build-bionic.sh, tools/build-hwui.sh and tools/build-framework-res.sh first.
# Usage: tools/surface-sync-check.sh
set -euo pipefail
cd "$(dirname "$0")/.."
# The display: MINATO_DISPLAY, by default the M4 plan's (tools/check-display.sh).
source tools/check-display.sh

# Every app process registers hwui's natives and loads the fonts of bionic's /system (ADR-0043 test 2): shared
# builds, which this check does not make, so it stops while graphics/tests/hwui_ready.py says one is not ready.
skipped=$(python3 graphics/tests/hwui_ready.py build/hwui/lib build/bionic/system)
if [[ -n "$skipped" ]]; then echo "$skipped"; exit 0; fi

NATIVE=build/native/macos-app
cmake --preset macos -B "$NATIVE" >/dev/null
cmake --build "$NATIVE" --target apk-run apk-convert >/dev/null
tools/build-framework-native.sh >/dev/null
tools/build-framework.sh >/dev/null
tools/build-java-test-app.sh surface-sync-test >/dev/null

python3 framework/tests/java_app_run.py --env "MINATO_BAR_INSETS=$MINATO_BAR_INSETS" \
  surface-sync-test io.github.kisame76.minato.test.surfacesync \
  android.app.Application build/art build/bionic/lib build/bionic/system \
  build/hwui/lib build/sources/icu/icu4c/source/stubdata/icudt75l.dat "$NATIVE/importer/converter/apk-convert" \
  "$NATIVE/runtime/apk-run" build/surface-sync-check build/framework-native/app_process64 \
  build/framework/framework.jar \
  build/framework-res/framework-res build/surface-sync-test/surface-sync-test.apk \
  fixtures/expected/surface-sync-test.logcat "$CHECK_DISPLAY,en-US"
