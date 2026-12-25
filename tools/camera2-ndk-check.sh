#!/usr/bin/env bash
# Runs ADR-0073 step f's NDK camera test on the Mac (framework/tests/java_app_run.py) on graphics/host's model cameras:
# builds apk-run, apk-convert and graphics-run for macOS into build/native/macos-checks, and app_process with
# libandroid_runtime.so (incremental), framework.jar and the apps every time, so it never tests an old binary; then
# camera2-ndk-test without the camera grant and its twin camera2-ndk-test-granted with it (MINATO_GRANT_CAMERA), each
# against Android 15's log (fixtures/expected/<app>.logcat, from tools/android-reference.sh --app <app>): the app's own
# JNI library opens the back camera through libcamera2ndk and runs capture sessions into libmediandk's image readers.
# Needs tools/build-art.sh, tools/build-bionic.sh, tools/build-hwui.sh and tools/build-framework-res.sh first.
# Usage: tools/camera2-ndk-check.sh
set -euo pipefail
cd "$(dirname "$0")/.."

skipped=$(python3 graphics/tests/hwui_ready.py build/hwui/lib build/bionic/system)
if [[ -n "$skipped" ]]; then echo "$skipped"; exit 0; fi

NATIVE=build/native/macos-checks
cmake --preset macos -B "$NATIVE" >/dev/null
cmake --build "$NATIVE" --target apk-run apk-convert graphics-run >/dev/null
tools/build-framework-native.sh >/dev/null
tools/build-framework.sh >/dev/null
status=0
for app in camera2-ndk-test camera2-ndk-test-granted; do
  tools/build-java-test-app.sh "$app" >/dev/null
  grant=denied package=io.github.kisame76.minato.test.camera2ndk class=$package.Camera2NdkApplication
  if [[ "$app" == camera2-ndk-test-granted ]]; then grant=granted package=${package}granted; fi
  MINATO_GRANT_CAMERA=$grant python3 framework/tests/java_app_run.py "$app" "$package" "$class" \
    build/art build/bionic/lib build/bionic/system build/hwui/lib build/sources/icu/icu4c/source/stubdata/icudt75l.dat \
    "$NATIVE/importer/converter/apk-convert" "$NATIVE/graphics/tests/graphics-run" "build/$app-check" \
    build/framework-native/app_process64 build/framework/framework.jar build/framework-res/framework-res \
    "build/$app/$app.apk" "fixtures/expected/$app.logcat" || status=1
done
exit $status
