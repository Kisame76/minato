#!/usr/bin/env bash
# Runs ADR-0073 step e's test of the legacy android.hardware.Camera's preview on the Mac
# (framework/tests/java_app_run.py) on graphics/host's model cameras, with the camera grant held (MINATO_GRANT_CAMERA):
# builds apk-run, apk-convert and graphics-run for macOS into build/native/macos-checks, and app_process with
# libandroid_runtime.so (incremental), framework.jar and the app every time, so it never tests an old binary; then
# camera-preview-test against Android 15's log (fixtures/expected/camera-preview-test.logcat, from
# tools/android-reference.sh --app camera-preview-test): the preview's frames into a SurfaceTexture and its
# callbacks, which every Android 15 camera gives alike, and the picture's turn. The front camera's turns are of the
# device lines, as the emulator has no front camera by itself: with one (-camera-front emulated) Android's are those
# below, mirrored first. The parameters set while the preview runs must reach the camera: the model logs what its
# repeating request asks for (MINATO_CAMERA_MODEL_LOG).
# Needs tools/build-art.sh, tools/build-bionic.sh, tools/build-hwui.sh and tools/build-framework-res.sh first.
# Usage: tools/camera-preview-check.sh
set -euo pipefail
cd "$(dirname "$0")/.."

skipped=$(python3 graphics/tests/hwui_ready.py build/hwui/lib build/bionic/system)
if [[ -n "$skipped" ]]; then echo "$skipped"; exit 0; fi
# The test's GL thread takes the frames into its SurfaceTexture: the Mac's ANGLE (MINATO_ANGLE).
ANGLE="$PWD/build/angle/angle/out/macos/libGLESv2.dylib"
if [[ ! -f "$ANGLE" ]]; then echo "skipped: $ANGLE is not built (tools/build-angle.sh)"; exit 0; fi

NATIVE=build/native/macos-checks
cmake --preset macos -B "$NATIVE" >/dev/null
cmake --build "$NATIVE" --target apk-run apk-convert graphics-run >/dev/null
tools/build-framework-native.sh >/dev/null
tools/build-framework.sh >/dev/null
tools/build-java-test-app.sh camera-preview-test >/dev/null
app=camera-preview-test
MINATO_GRANT_CAMERA=granted MINATO_CAMERA_MODEL_LOG=1 MINATO_ANGLE="$ANGLE" \
  python3 framework/tests/java_app_run.py --log "build/$app-check.log" "$app" \
  io.github.kisame76.minato.test.camerapreview \
  io.github.kisame76.minato.test.camerapreview.PreviewApplication build/art build/bionic/lib \
  build/bionic/system build/hwui/lib build/sources/icu/icu4c/source/stubdata/icudt75l.dat \
  "$NATIVE/importer/converter/apk-convert" "$NATIVE/graphics/tests/graphics-run" "build/$app-check" \
  build/framework-native/app_process64 build/framework/framework.jar build/framework-res/framework-res \
  "build/$app/$app.apk" fixtures/expected/$app.logcat | tee "build/$app-check.txt"
for line in "the picture's turn without setDisplayOrientation: -1 0 1 0 -1 1" "setDisplayOrientation 90: 0 1 0 -1 0 1" \
    "setDisplayOrientation 180: 1 0 0 0 1 0" "setDisplayOrientation 270: 0 -1 1 1 0 0" \
    "setDisplayOrientation 45: java.lang.RuntimeException set display orientation failed" \
    "setDisplayOrientation 0: -1 0 1 0 -1 1"; do
  if ! grep -qxF "  device: I/$app-device: front: $line" "build/$app-check.txt"; then
    echo "FAIL: no device line \"front: $line\""
    exit 1
  fi
done
# Camera 0's array is 4032 x 3024 and the preview's shape its own; half the zoom's 99 steps to 8.
for asked in "compensation 0, lock 0, flash 0, white balance 1, zoom 4.46" \
    "compensation 0, lock 0, flash 2, white balance 1, zoom 4.46" "compensation [1-9][0-9]*, lock 1, flash 0" \
    "exposure 1 at 1813 1360 2217 1662 1000," "focus 1 at 0 0 2015 1511 1,"; do
  if ! grep -qE "^camera model: camera 0 repeats with .*$asked" "build/$app-check.log"; then
    echo "FAIL: the camera was not asked for \"$asked\""
    exit 1
  fi
done
