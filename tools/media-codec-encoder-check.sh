#!/usr/bin/env bash
# Runs the test of MediaCodec's AAC encoder on the Mac (framework/tests/java_app_run.py): media-codec-encoder-test
# against Android 15's log on apk-runner-35 (fixtures/expected/media-codec-encoder-test.logcat, from
# tools/android-reference.sh --app media-codec-encoder-test): MediaCodecList's AAC encoders, and a second of a sine
# encoded at 48000 Hz stereo and 44100 Hz mono, its outputs by structure (csd-0 first, the units' times, the end) and
# decoded back. AAC encodes on the runtime's AudioToolbox (APKRT_NR_AUDIO_CODEC's encoder ops).
# It builds apk-run and apk-convert for macOS into build/native/macos-app (or $NATIVE), and app_process with
# libandroid_runtime.so, framework.jar and the app every time.
# Needs tools/build-art.sh, tools/build-bionic.sh, tools/build-hwui.sh and tools/build-framework-res.sh first.
# Usage: tools/media-codec-encoder-check.sh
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
app=media-codec-encoder-test
tools/build-java-test-app.sh "$app" >/dev/null
python3 framework/tests/java_app_run.py "$app" io.github.kisame76.minato.test.mediacodecencoder \
  io.github.kisame76.minato.test.mediacodecencoder.EncoderApplication build/art "$BIONIC/lib" "$BIONIC/system" \
  build/hwui/lib build/sources/icu/icu4c/source/stubdata/icudt75l.dat "$NATIVE/importer/converter/apk-convert" \
  "$NATIVE/runtime/apk-run" "build/$app-check" build/framework-native/app_process64 build/framework/framework.jar \
  build/framework-res/framework-res "build/$app/$app.apk" "fixtures/expected/$app.logcat"
echo "media-codec-encoder-check ok"
