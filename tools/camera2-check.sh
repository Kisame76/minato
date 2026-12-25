#!/usr/bin/env bash
# Runs ADR-0073's camera2 test on the Mac (framework/tests/java_app_run.py) on graphics/host's model cameras: builds
# apk-run, apk-convert and graphics-run for macOS into build/native/macos-checks, and app_process with
# libandroid_runtime.so (incremental), framework.jar and the apps every time, so it never tests an old binary; then
# camera2-test without the camera grant and its twin camera2-test-granted with it (MINATO_GRANT_CAMERA), each
# against Android 15's log (fixtures/expected/<app>.logcat, from tools/android-reference.sh --app <app>): CameraManager,
# openCamera, a capture session with a SurfaceTexture preview and YUV_420_888 and JPEG ImageReaders, the 3A
# triggers, stills, the stop, a new session and a second device on the same surfaces and the closes, as every Android
# 15 camera answers them. The model's two cameras do not run together, as the iPhone's, which the emulator's one cannot
# show: the granted twin's device lines must say that another camera's open takes the camera from its device
# (onDisconnected, no error), twice. Then camera2-controls-test with the grant: the zoom ratio and the torch, through a
# request and through CameraManager, each as a rule of the camera's flash unit and zoom range. Then
# camera2-sessions-test with the grant: a session with session parameters, and the refusals of what a camera does not
# list (extensions, offline processing, high speed, HLG10, DNG files), each as a rule for any camera.
# Needs tools/build-art.sh, tools/build-bionic.sh, tools/build-hwui.sh and tools/build-framework-res.sh first.
# Usage: tools/camera2-check.sh
set -euo pipefail
cd "$(dirname "$0")/.."

skipped=$(python3 graphics/tests/hwui_ready.py build/hwui/lib build/bionic/system)
if [[ -n "$skipped" ]]; then echo "$skipped"; exit 0; fi
# The test's GL thread takes the preview's frames into its SurfaceTexture: the Mac's ANGLE (MINATO_ANGLE).
ANGLE="$PWD/build/angle/angle/out/macos/libGLESv2.dylib"
if [[ ! -f "$ANGLE" ]]; then echo "skipped: $ANGLE is not built (tools/build-angle.sh)"; exit 0; fi

NATIVE=build/native/macos-checks
cmake --preset macos -B "$NATIVE" >/dev/null
cmake --build "$NATIVE" --target apk-run apk-convert graphics-run >/dev/null
tools/build-framework-native.sh >/dev/null
tools/build-framework.sh >/dev/null
# The model draws each frame in 20 ms, as a busy GPU does, so that a stop comes while a frame is drawn, whose result must
# still come before the session's onReady.
export MINATO_CAMERA_MODEL_DRAW_MS=20
status=0
for app in camera2-test camera2-test-granted camera2-controls-test camera2-sessions-test; do
  tools/build-java-test-app.sh "$app" >/dev/null
  grant=denied package=io.github.kisame76.minato.test.camera2 class=$package.Camera2Application
  if [[ "$app" == camera2-test-granted ]]; then grant=granted package=${package}granted; fi
  if [[ "$app" == camera2-controls-test ]]; then
    grant=granted package=io.github.kisame76.minato.test.camera2controls class=$package.Camera2ControlsApplication
  fi
  if [[ "$app" == camera2-sessions-test ]]; then
    grant=granted package=io.github.kisame76.minato.test.camera2sessions class=$package.Camera2SessionsApplication
  fi
  MINATO_GRANT_CAMERA=$grant MINATO_ANGLE="$ANGLE" python3 framework/tests/java_app_run.py "$app" "$package" "$class" \
    build/art build/bionic/lib build/bionic/system build/hwui/lib build/sources/icu/icu4c/source/stubdata/icudt75l.dat \
    "$NATIVE/importer/converter/apk-convert" "$NATIVE/graphics/tests/graphics-run" "build/$app-check" \
    build/framework-native/app_process64 build/framework/framework.jar build/framework-res/framework-res \
    "build/$app/$app.apk" "fixtures/expected/$app.logcat" | tee "build/$app-check.txt" || status=1
done
# Android's cameraserver now and then gives a result after onReady; Minato's sessions do not.
if ! grep -qxF "  device: I/camera2-test-granted-device: results after the stop's onReady: none true" \
    build/camera2-test-granted-check.txt; then
  echo "FAIL: a result came after the stop's onReady"
  status=1
fi
for round in 1 2; do
  for line in "round $round, the first camera: configured true, 3 frames within 5 s true" \
      "round $round, another camera's open: opened true, the first one's onDisconnected true, error -1, both closed true"; do
    if ! grep -qxF "  device: I/camera2-test-granted-device: $line" build/camera2-test-granted-check.txt; then
      echo "FAIL: no device line \"$line\""
      status=1
    fi
  done
done
exit $status
