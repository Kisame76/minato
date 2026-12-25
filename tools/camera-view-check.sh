#!/usr/bin/env bash
# Runs ADR-0073's test of a camera's picture in the app's views on the Mac (framework/tests/java_app_run.py): builds
# graphics-run and apk-convert for macOS into build/native/macos-checks, and app_process with libandroid_runtime.so
# (incremental), framework.jar and the app every time; then camera-view-test with the camera grant against Android 15's
# log (fixtures/expected/camera-view-test.logcat, from tools/android-reference.sh --app camera-view-test): Camera2 and
# the legacy Camera into a SurfaceView, for Camera2 scaled into its place as CameraX does it, and into a TextureView, on
# graphics/host's model cameras (back at 90 degrees, front at 270). What Android's emulator cannot show, as its camera
# is another, this script checks in the log itself: every preview is upright in its view, by the transform of the
# frames drawn into the SurfaceView's layer (MINATO_CAMERA_MODEL_LOG) and by the corners of the TextureView's picture,
# and the scaled SurfaceView's layer has its place on the screen (MINATO_SESSION_LAYERS and
# MINATO_WINDOW_WATCH).
# Needs tools/build-art.sh, tools/build-bionic.sh, tools/build-hwui.sh, tools/build-framework-res.sh and
# tools/build-angle.sh first.
# Usage: tools/camera-view-check.sh
set -euo pipefail
cd "$(dirname "$0")/.."

skipped=$(python3 graphics/tests/hwui_ready.py build/hwui/lib build/bionic/system)
if [[ -n "$skipped" ]]; then echo "$skipped"; exit 0; fi
ANGLE="$PWD/build/angle/angle/out/macos/libGLESv2.dylib"
if [[ ! -f "$ANGLE" ]]; then echo "skipped: $ANGLE is not built (tools/build-angle.sh)"; exit 0; fi

NATIVE=build/native/macos-checks
cmake --preset macos -B "$NATIVE" >/dev/null
cmake --build "$NATIVE" --target apk-run apk-convert graphics-run >/dev/null
tools/build-framework-native.sh >/dev/null
tools/build-framework.sh >/dev/null
app=camera-view-test
tools/build-java-test-app.sh "$app" >/dev/null
status=0
MINATO_GRANT_CAMERA=granted MINATO_CAMERA_MODEL_LOG=1 MINATO_ANGLE="$ANGLE" MINATO_SESSION_LAYERS=1 \
  MINATO_WINDOW_WATCH=hidden \
  python3 framework/tests/java_app_run.py --log "build/$app-check.log" "$app" \
  io.github.kisame76.minato.test.cameraview android.app.Application build/art build/bionic/lib build/bionic/system \
  build/hwui/lib build/sources/icu/icu4c/source/stubdata/icudt75l.dat \
  "$NATIVE/importer/converter/apk-convert" "$NATIVE/graphics/tests/graphics-run" "build/$app-check" \
  build/framework-native/app_process64 build/framework/framework.jar build/framework-res/framework-res \
  "build/$app/$app.apk" "fixtures/expected/$app.logcat" 1290x2796@3,en-US || status=1

# The model's bars run from white at the left to black at the right: turned clockwise for the back camera, white is at
# the top; the front camera's are mirrored first, so white is at the bottom.
expect() {  # <count> <text>
  local found
  found=$(grep -cF -- "$2" "build/$app-check.log" || true)
  if (( found != $1 )); then echo "FAIL: $found lines, not $1, with \"$2\""; status=1; fi
}
for api in Camera2 Camera; do
  expect 1 "$api, TextureView, back camera: transform 0 -1 1 -1 0 1, corners light light dark dark"
  expect 1 "$api, TextureView, front camera: transform 0 1 0 -1 0 1, corners dark dark light light"
done
# As the back camera of Android 15 has them: Camera2 has a surface of the camera size scaled into its place, Camera its place.
expect 1 "Camera2, SurfaceView, front camera: surface 1280 x 720, changed 1 times, at least 10 frames in 2 s true"
expect 1 "Camera, SurfaceView, front camera: surface 720 x 1280, changed 1 times, at least 10 frames in 2 s true"
# Two previews of each camera into a SurfaceView, Camera2's and the legacy Camera's.
expect 2 "camera model: camera 0, 1280 x 720 into a window, transform 4"
expect 2 "camera model: camera 1, 1280 x 720 into a window, transform 5"
expect 4 " into a window, transform "
expect 4 "window host: a surface below the window at 0, 0, 720 x 1280"
exit $status
