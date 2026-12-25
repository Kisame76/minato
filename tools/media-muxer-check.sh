#!/usr/bin/env bash
# Runs the test of MediaMuxer on the Mac (framework/tests/java_app_run.py): media-muxer-test against Android 15's log on
# apk-runner-35 (fixtures/expected/media-muxer-test.logcat, from tools/android-reference.sh --app media-muxer-test):
# MP4 and 3GP files from test streams, made units and both encoders, box by box and as MediaExtractor reads them, and
# the NDK's AMediaMuxer. The writer's own test is ctest's runtime.mp4_writer.
# It builds graphics-run, whose host has VideoToolbox's encoder, and apk-convert for macOS into
# build/native/macos-checks (or $NATIVE), and app_process with libandroid_runtime.so, framework.jar and the app every
# time.
# Needs tools/build-art.sh, tools/build-bionic.sh, tools/build-front-libs.sh, tools/build-hwui.sh and
# tools/build-framework-res.sh first.
# Usage: tools/media-muxer-check.sh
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
app=media-muxer-test
package=io.github.kisame76.minato.test.mediamuxer
tools/build-java-test-app.sh "$app" >/dev/null
MINATO_ANGLE="$ANGLE" python3 framework/tests/java_app_run.py "$app" "$package" "$package.MuxerApplication" build/art \
  "$BIONIC/lib" "$BIONIC/system" build/hwui/lib build/sources/icu/icu4c/source/stubdata/icudt75l.dat \
  "$NATIVE/importer/converter/apk-convert" "$NATIVE/graphics/tests/graphics-run" "build/$app-check" \
  build/framework-native/app_process64 build/framework/framework.jar build/framework-res/framework-res \
  "build/$app/$app.apk" "fixtures/expected/$app.logcat"
echo "media-muxer-check ok"
