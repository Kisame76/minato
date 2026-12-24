#!/usr/bin/env bash
# Runs ADR-0073's characteristics test on the Mac (framework/tests/java_app_run.py) on graphics/host's model cameras:
# camera-characteristics-test without the camera grant and its twin camera-characteristics-test-granted with it
# (MINATO_GRANT_CAMERA), each compared by rule with Android 15's log (fixtures/expected/<app>.logcat, from
# tools/android-reference.sh --app <app>) by framework/tests/camera_characteristics_compare.py, as the emulator's FULL
# camera and Minato's LIMITED ones list different values. Builds apk-run, apk-convert and graphics-run for macOS into
# build/native/macos-checks, and app_process, framework.jar and the apps every time, so it never tests an old binary.
# Needs tools/build-art.sh, tools/build-bionic.sh, tools/build-hwui.sh and tools/build-framework-res.sh first.
# Usage: tools/camera-characteristics-check.sh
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
for app in camera-characteristics-test camera-characteristics-test-granted; do
  tools/build-java-test-app.sh "$app" >/dev/null
  grant=denied package=io.github.kisame76.minato.test.cameracharacteristics
  if [[ "$app" == *-granted ]]; then grant=granted package=${package}granted; fi
  log="build/$app-check.log"
  # The runner's own line by line comparison fails by design (FULL against LIMITED); the rules below decide.
  MINATO_GRANT_CAMERA=$grant python3 framework/tests/java_app_run.py --log "$log" "$app" "$package" \
    io.github.kisame76.minato.test.cameracharacteristics.CameraApplication \
    build/art build/bionic/lib build/bionic/system build/hwui/lib build/sources/icu/icu4c/source/stubdata/icudt75l.dat \
    "$NATIVE/importer/converter/apk-convert" "$NATIVE/graphics/tests/graphics-run" "build/$app-check" \
    build/framework-native/app_process64 build/framework/framework.jar build/framework-res/framework-res \
    "build/$app/$app.apk" "fixtures/expected/$app.logcat" >/dev/null || true
  python3 framework/tests/camera_characteristics_compare.py "$log" "fixtures/expected/$app.logcat" "$app" || status=1
done
exit $status
