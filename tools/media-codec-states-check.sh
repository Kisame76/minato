#!/usr/bin/env bash
# Runs the tests of MediaCodec's states on the Mac (framework/tests/java_app_run.py), against Android 15's logs on
# apk-runner-35 (fixtures/expected/<app>.logcat, from tools/android-reference.sh --app <app>):
# - media-codec-reset-test: an Opus decoder reset after an error, from each state and with a callback set, an AAC
#   encoder's reset, each codec used again after it, and a released codec's;
# - media-codec-flush-test: flush and start in asynchronous mode, as a player seeks, and flush, stop, reset and release
#   while another thread waits in a dequeue.
# It builds apk-run and apk-convert for macOS into build/native/macos-app (or $NATIVE), and app_process with
# libandroid_runtime.so, framework.jar and the apps every time.
# Needs tools/build-art.sh, tools/build-bionic.sh, tools/build-hwui.sh and tools/build-framework-res.sh first.
# Usage: tools/media-codec-states-check.sh
set -euo pipefail
cd "$(dirname "$0")/.."

skipped=$(python3 graphics/tests/hwui_ready.py build/hwui/lib build/bionic/system)
if [[ -n "$skipped" ]]; then echo "$skipped"; exit 0; fi

NATIVE=${NATIVE:-build/native/macos-app}
BIONIC=${BIONIC:-build/bionic}
cmake --preset macos -B "$NATIVE" >/dev/null
cmake --build "$NATIVE" --target apk-run apk-convert >/dev/null
tools/build-framework-native.sh >/dev/null
tools/build-framework.sh >/dev/null
for name in reset flush; do
  app=media-codec-$name-test package=io.github.kisame76.minato.test.mediacodec$name
  [[ $name == reset ]] && class=ResetApplication || class=FlushApplication
  tools/build-java-test-app.sh "$app" >/dev/null
  python3 framework/tests/java_app_run.py "$app" "$package" "$package.$class" build/art "$BIONIC/lib" \
    "$BIONIC/system" build/hwui/lib build/sources/icu/icu4c/source/stubdata/icudt75l.dat \
    "$NATIVE/importer/converter/apk-convert" "$NATIVE/runtime/apk-run" "build/$app-check" \
    build/framework-native/app_process64 build/framework/framework.jar build/framework-res/framework-res \
    "build/$app/$app.apk" "fixtures/expected/$app.logcat"
done
echo "media-codec-states-check ok"
