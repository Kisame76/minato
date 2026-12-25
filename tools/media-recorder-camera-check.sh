#!/usr/bin/env bash
# Runs the test of MediaRecorder with the camera as its video source on the Mac (framework/tests/java_app_run.py), on
# graphics/host's model cameras: media-recorder-camera-test against Android 15's log on apk-runner-35
# (fixtures/expected/media-recorder-camera-test.logcat, from tools/android-reference.sh --app
# media-recorder-camera-test): the legacy Camera unlocked and given to the recorder, the recorder's own camera and
# Camera2 into the recorder's surface, each recorded with a 440 Hz tone from the microphone (MINATO_AUDIO_INPUT_FILE, a
# WAV file made here) and read back.
# It builds graphics-run, whose host has VideoToolbox's encoder, and apk-convert for macOS into
# build/native/macos-checks (or $NATIVE), and app_process with libandroid_runtime.so, framework.jar and the app every
# time.
# Needs tools/build-art.sh, tools/build-bionic.sh, tools/build-front-libs.sh, tools/build-hwui.sh and
# tools/build-framework-res.sh first.
# Usage: tools/media-recorder-camera-check.sh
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
app=media-recorder-camera-test
package=io.github.kisame76.minato.test.mediarecordercamera
tools/build-java-test-app.sh "$app" >/dev/null

mkdir -p "build/$app-check"
tone="build/$app-check.wav"
python3 -I - "$tone" <<'PY'
import math, struct, sys, wave
with wave.open(sys.argv[1], "wb") as out:
    out.setnchannels(1)
    out.setsampwidth(2)
    out.setframerate(44100)
    tone = (int(12000 * math.sin(2 * math.pi * 440 * n / 44100)) for n in range(3 * 44100))
    out.writeframes(b"".join(struct.pack("<h", sample) for sample in tone))
PY
MINATO_GRANT_CAMERA=granted MINATO_GRANT_MICROPHONE=granted MINATO_AUDIO_INPUT_FILE="$tone" MINATO_ANGLE="$ANGLE" \
  python3 framework/tests/java_app_run.py "$app" "$package" "$package.CameraRecorderApplication" build/art \
  "$BIONIC/lib" "$BIONIC/system" build/hwui/lib build/sources/icu/icu4c/source/stubdata/icudt75l.dat \
  "$NATIVE/importer/converter/apk-convert" "$NATIVE/graphics/tests/graphics-run" "build/$app-check" \
  build/framework-native/app_process64 build/framework/framework.jar build/framework-res/framework-res \
  "build/$app/$app.apk" "fixtures/expected/$app.logcat"
echo "media-recorder-camera-check ok"
