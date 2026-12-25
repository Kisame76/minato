#!/usr/bin/env bash
# Runs the tests of MediaCodec's H.264 encoder on the Mac (framework/tests/java_app_run.py), each against Android 15's
# log on apk-runner-35 (fixtures/expected/<app>.logcat, from tools/android-reference.sh --app <app>):
# media-codec-video-encoder-test, frames encoded from input images and buffers, and media-codec-input-surface-test,
# frames drawn into the encoder's input surface by OpenGL ES, a Canvas and a decoder. The outputs are compared by
# structure (the parameter sets first, the units' times and key frames, the end) and decoded back. Encoder and decoder
# run on graphics/host's VideoToolbox through graphics-run.
# It builds apk-convert and graphics-run for macOS into build/native/macos-checks (or $NATIVE), and app_process with
# libandroid_runtime.so, framework.jar and the app every time.
# Needs tools/build-art.sh, tools/build-bionic.sh, tools/build-hwui.sh, tools/build-framework-res.sh,
# tools/build-front-libs.sh and tools/build-angle.sh first.
# Usage: tools/media-codec-video-encoder-check.sh
set -euo pipefail
cd "$(dirname "$0")/.."

skipped=$(python3 graphics/tests/hwui_ready.py build/hwui/lib build/bionic/system)
if [[ -n "$skipped" ]]; then echo "$skipped"; exit 0; fi
ANGLE="$PWD/build/angle/angle/out/macos/libGLESv2.dylib"
if [[ ! -f "$ANGLE" ]]; then echo "skipped: $ANGLE is not built (tools/build-angle.sh)"; exit 0; fi

NATIVE=${NATIVE:-build/native/macos-checks}
BIONIC=${BIONIC:-build/bionic}
cmake --preset macos -B "$NATIVE" >/dev/null
cmake --build "$NATIVE" --target apk-convert graphics-run >/dev/null
tools/build-framework-native.sh >/dev/null
tools/build-framework.sh >/dev/null
# run <app> <package> <application class>
run() {
  local app=$1 package=io.github.kisame76.minato.test.$2
  tools/build-java-test-app.sh "$app" >/dev/null
  MINATO_ANGLE="$ANGLE" python3 framework/tests/java_app_run.py --log "build/$app.log" "$app" "$package" \
    "$package.$3" build/art "$BIONIC/lib" "$BIONIC/system" build/hwui/lib \
    build/sources/icu/icu4c/source/stubdata/icudt75l.dat \
    "$NATIVE/importer/converter/apk-convert" "$NATIVE/graphics/tests/graphics-run" "build/$app-check" \
    build/framework-native/app_process64 build/framework/framework.jar build/framework-res/framework-res \
    "build/$app/$app.apk" "fixtures/expected/$app.logcat"
}
run media-codec-video-encoder-test mediacodecvideoencoder VideoEncoderApplication
run media-codec-input-surface-test mediacodecinputsurface InputSurfaceApplication
# The pictures drawn by OpenGL ES, which the encoder of Android's emulator does not get, so that no reference has them.
for line in "640x360: decoded 30 frames, the bar in its place in 30, the green by BT.601" \
            "1280x720: decoded 10 frames, the bar in its place in 10, the green by BT.709" \
            "decoder: decoded 30 frames, the bar in its place in 30, the green by BT.601"; do
  grep -qF -- "$line" build/media-codec-input-surface-test.log || { echo "FAIL: no line \"$line\"" >&2; exit 1; }
done
echo "media-codec-video-encoder-check ok"
