#!/usr/bin/env bash
# Runs the test of ImageDecoder's sources that open a file descriptor on the Mac
# (framework/tests/java_app_run.py): builds apk-run and apk-convert for macOS into build/native/macos-app, and
# app_process with libandroid_runtime.so (incremental), framework.jar and image-decoder-test every time, so it
# never tests an old binary; then starts image-decoder-test through app_process and compares its log with
# Android 15's on apk-runner-35 (fixtures/expected/image-decoder-test.logcat, from tools/android-reference.sh
# --app image-decoder-test): a File, file and content Uris, a raw resource's Uri, descriptors with an offset and a
# length, an animated GIF, which hwui's ImageDecoder_nCreateFd opens (patch 0014).
# Needs tools/build-art.sh, tools/build-bionic.sh, tools/build-hwui.sh and tools/build-framework-res.sh first.
# HWUI (default build/hwui) is the hwui build to run with.
# Usage: tools/image-decoder-check.sh
set -euo pipefail
cd "$(dirname "$0")/.."

# Every app process registers hwui's natives and loads the fonts of bionic's /system (ADR-0043 test 2): shared
# builds, which this check does not make, so it stops while graphics/tests/hwui_ready.py says one is not ready.
skipped=$(python3 graphics/tests/hwui_ready.py "${HWUI:-build/hwui}/lib" build/bionic/system)
if [[ -n "$skipped" ]]; then echo "$skipped"; exit 0; fi

NATIVE=build/native/macos-app
cmake --preset macos -B "$NATIVE" >/dev/null
cmake --build "$NATIVE" --target apk-run apk-convert >/dev/null
tools/build-framework-native.sh >/dev/null
tools/build-framework.sh >/dev/null
tools/build-java-test-app.sh image-decoder-test >/dev/null

python3 framework/tests/java_app_run.py image-decoder-test io.github.kisame76.minato.test.imagedecoder \
  io.github.kisame76.minato.test.imagedecoder.ImageDecoderApplication build/art build/bionic/lib \
  build/bionic/system "${HWUI:-build/hwui}/lib" build/sources/icu/icu4c/source/stubdata/icudt75l.dat \
  "$NATIVE/importer/converter/apk-convert" "$NATIVE/runtime/apk-run" build/image-decoder-check \
  build/framework-native/app_process64 build/framework/framework.jar build/framework-res/framework-res \
  build/image-decoder-test/image-decoder-test.apk fixtures/expected/image-decoder-test.logcat
