#!/usr/bin/env bash
# Runs audio-capabilities-test (what Media3's ExoPlayer asks the audio manager on API 32 to 35 before its first
# audio track, in its order, on a playback thread of its own) on the Mac (framework/tests/java_app_run.py): builds
# apk-run and apk-convert for macOS into build/native/macos-app, app_process with libandroid_runtime.so
# (incremental), framework.jar and the app every time, then starts the app through app_process and compares its log
# with Android 15's (fixtures/expected/audio-capabilities-test.logcat, from tools/android-reference.sh): the
# spatializer and its listeners, the devices for media, the direct profiles and playback, the loudness controller
# with its decoder, and the rules for wrong arguments. Without the spatializer's and the devices' answers the app
# ends on its playback thread with NullPointerException, as an ExoPlayer app's playback does. Needs
# tools/build-art.sh, tools/build-bionic.sh, tools/build-hwui.sh and tools/build-framework-res.sh first.
# Usage: tools/audio-capabilities-check.sh
set -euo pipefail
cd "$(dirname "$0")/.."

skipped=$(python3 graphics/tests/hwui_ready.py build/hwui/lib build/bionic/system)
if [[ -n "$skipped" ]]; then echo "$skipped"; exit 0; fi

NATIVE=build/native/macos-app
cmake --preset macos -B "$NATIVE" >/dev/null
cmake --build "$NATIVE" --target apk-run apk-convert >/dev/null
tools/build-framework-native.sh >/dev/null
tools/build-framework.sh >/dev/null

app=audio-capabilities-test
tools/build-java-test-app.sh "$app" >/dev/null
python3 framework/tests/java_app_run.py \
  --lifecycle start "$app" io.github.kisame76.minato.test.audiocapabilities \
  io.github.kisame76.minato.test.audiocapabilities.CapabilitiesApplication \
  build/art build/bionic/lib build/bionic/system build/hwui/lib build/sources/icu/icu4c/source/stubdata/icudt75l.dat \
  "$NATIVE/importer/converter/apk-convert" "$NATIVE/runtime/apk-run" "build/$app-check" \
  build/framework-native/app_process64 build/framework/framework.jar build/framework-res/framework-res \
  "build/$app/$app.apk" "fixtures/expected/$app.logcat" 1290x2796@3,en-US
