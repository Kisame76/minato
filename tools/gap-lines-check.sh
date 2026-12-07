#!/usr/bin/env bash
# Runs the test of the runtime's gap scan on the Mac (framework/tests/java_app_run.py): builds apk-run and apk-convert
# for macOS into build/native/macos-app, and app_process (incremental), framework.jar with its list of the Android types
# Minato lacks (about 10 s) and gap-lines-test (seconds) every time, so it never tests an old binary; then starts the
# app through app_process as a real session does (MINATO_LOADER_LOG) and checks the runtime's lines
# (runtime/src/gaps.h): the reading line, then the one type the app's dex file names that the boot class path lacks,
# android.net.sip.SipManager, once, then the summary. The app's own log is compared with Android 15's,
# fixtures/expected/gap-lines-test.logcat (tools/android-reference.sh --app gap-lines-test).
# Needs tools/build-art.sh, tools/build-bionic.sh, tools/build-hwui.sh and tools/build-framework-res.sh first.
# Usage: tools/gap-lines-check.sh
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
tools/build-java-test-app.sh gap-lines-test >/dev/null

GAP="I/apkrt   : gap class android.net.sip.SipManager (refs 1)"
MINATO_LOADER_LOG=1 python3 framework/tests/java_app_run.py \
  --once "$GAP" --in-order "I/apkrt   : gap scan: reading 1 APK file" --in-order "$GAP" \
  --in-order "I/apkrt   : gap scan: 1 missing Android type in 1 dex file (" \
  gap-lines-test io.github.kisame76.minato.test.gaplines io.github.kisame76.minato.test.gaplines.GapLinesApplication \
  build/art build/bionic/lib build/bionic/system build/hwui/lib build/sources/icu/icu4c/source/stubdata/icudt75l.dat \
  "$NATIVE/importer/converter/apk-convert" "$NATIVE/runtime/apk-run" build/gap-lines-check \
  build/framework-native/app_process64 build/framework/framework.jar build/framework-res/framework-res \
  build/gap-lines-test/gap-lines-test.apk fixtures/expected/gap-lines-test.logcat
