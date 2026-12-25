#!/usr/bin/env bash
# Runs nfc-ndef-test on the Mac (framework/tests/java_app_run.py): NFC's NDEF data without an NFC adapter, as apps that
# write tags or read NDEF bytes use it: the record builders, a message's bytes and those bytes parsed back, a parcel
# round trip, a smart poster's URI, a chunked record, and malformed bytes and parcels with the exception and message
# Android gives. It builds apk-run and apk-convert for macOS into build/native/macos-app, and app_process with
# libandroid_runtime.so (incremental), framework.jar and nfc-ndef-test every time, so it never tests an old binary;
# then starts the app through app_process and compares its log with Android 15's on apk-runner-35-bare
# (fixtures/expected/nfc-ndef-test.logcat, from tools/android-reference.sh --app nfc-ndef-test).
# Needs tools/build-art.sh, tools/build-bionic.sh, tools/build-hwui.sh and tools/build-framework-res.sh first.
# Usage: tools/nfc-ndef-check.sh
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
tools/build-java-test-app.sh nfc-ndef-test >/dev/null

python3 framework/tests/java_app_run.py nfc-ndef-test io.github.kisame76.minato.test.nfcndef \
  io.github.kisame76.minato.test.nfcndef.NdefApplication build/art build/bionic/lib \
  build/bionic/system build/hwui/lib build/sources/icu/icu4c/source/stubdata/icudt75l.dat \
  "$NATIVE/importer/converter/apk-convert" "$NATIVE/runtime/apk-run" build/nfc-ndef-check \
  build/framework-native/app_process64 build/framework/framework.jar build/framework-res/framework-res \
  build/nfc-ndef-test/nfc-ndef-test.apk fixtures/expected/nfc-ndef-test.logcat
