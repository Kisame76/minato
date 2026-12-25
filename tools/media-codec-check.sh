#!/usr/bin/env bash
# Runs ADR-0060 e2b's test of MediaCodec on the Mac (framework/tests/java_app_run.py): builds apk-run, apk-convert
# and graphics-run for macOS into build/native/macos-checks, and app_process with libandroid_runtime.so
# (incremental), framework.jar and the app every time, so it never tests an old binary; then media-codec-test against
# Android 15's log (fixtures/expected/media-codec-test.logcat, from tools/android-reference.sh --app
# media-codec-test): H.264 decoded in ByteBuffer mode from Minato's own streams, synchronously, asynchronously and
# across a flush, each frame by its time, flags and its samples' CRC32s, the refusals, and the NDK's AMediaCodec
# through the app's JNI library; ADR-0060 e2c: frames rendered into ImageReader's, AImageReader's and a
# SurfaceTexture's surfaces. The decoder runs on graphics/host's VideoToolbox through graphics-run. Then
# media-codec-adaptive-test the same way: H.264 and HEVC streams that change their size in one decoder; and
# media-codec-vp9-av1-test: VP9 and AV1, on a Mac whose VideoToolbox has both (AV1 from the M3 on).
# Needs tools/build-art.sh, tools/build-bionic.sh, tools/build-hwui.sh, tools/build-framework-res.sh and
# tools/build-angle.sh first.
# Usage: tools/media-codec-check.sh
set -euo pipefail
cd "$(dirname "$0")/.."

skipped=$(python3 graphics/tests/hwui_ready.py build/hwui/lib build/bionic/system)
if [[ -n "$skipped" ]]; then echo "$skipped"; exit 0; fi
# The SurfaceTexture run (ADR-0060 e2c2) draws through EGL: ANGLE's.
ANGLE="$PWD/build/angle/angle/out/macos/libGLESv2.dylib"
if [[ ! -f "$ANGLE" ]]; then echo "skipped: $ANGLE is not built (tools/build-angle.sh)"; exit 0; fi

NATIVE=build/native/macos-checks
cmake --preset macos -B "$NATIVE" >/dev/null
cmake --build "$NATIVE" --target apk-run apk-convert graphics-run >/dev/null
tools/build-framework-native.sh >/dev/null
tools/build-framework.sh >/dev/null
for app in media-codec-test:mediacodec.MediaCodecApplication \
  media-codec-adaptive-test:mediacodecadaptive.AdaptiveApplication \
  media-codec-vp9-av1-test:mediacodecvp9av1.Vp9Av1Application; do
  class="io.github.kisame76.minato.test.${app#*:}"
  app="${app%%:*}"
  tools/build-java-test-app.sh "$app" >/dev/null
  MINATO_ANGLE="$ANGLE" python3 framework/tests/java_app_run.py "$app" "${class%.*}" "$class" build/art \
    build/bionic/lib build/bionic/system build/hwui/lib build/sources/icu/icu4c/source/stubdata/icudt75l.dat \
    "$NATIVE/importer/converter/apk-convert" "$NATIVE/graphics/tests/graphics-run" "build/$app-check" \
    build/framework-native/app_process64 build/framework/framework.jar build/framework-res/framework-res \
    "build/$app/$app.apk" "fixtures/expected/$app.logcat"
done
