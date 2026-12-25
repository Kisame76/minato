#!/usr/bin/env bash
# Runs CameraX over ADR-0073's camera2 on the Mac (framework/tests/java_app_run.py) on graphics/host's model cameras:
# builds apk-run, apk-convert and graphics-run for macOS into build/native/macos-checks, and app_process with
# libandroid_runtime.so (incremental), framework.jar and the app every time, so it never tests an old binary; then
# camerax-test (androidx.camera 1.7.0, tools/build-camerax-test.sh) with the camera grant in a session of a phone's
# size, against Android 15's log (fixtures/expected/camerax-test.logcat, from tools/android-reference.sh --app
# camerax-test): a preview, photos and analysis images bound together, photos in memory and in a file, zoom, tap to
# focus, the torch, the lifecycle's stop and start, unbindAll and the same use cases bound again.
# Skips without the libraries (tools/fetch-camerax-libraries.py --fetch, on request).
# Needs tools/build-art.sh, tools/build-bionic.sh, tools/build-hwui.sh and tools/build-framework-res.sh first.
# Usage: tools/camerax-check.sh
set -euo pipefail
cd "$(dirname "$0")/.."

if ! /usr/bin/python3 tools/fetch-camerax-libraries.py >/dev/null 2>&1; then
  echo "skipped: camerax-test: no CameraX libraries (tools/fetch-camerax-libraries.py --fetch, on request)"; exit 0
fi
skipped=$(python3 graphics/tests/hwui_ready.py build/hwui/lib build/bionic/system)
if [[ -n "$skipped" ]]; then echo "$skipped"; exit 0; fi
# The TextureView takes the preview's frames in a GL context of its own: the Mac's ANGLE (MINATO_ANGLE).
ANGLE="$PWD/build/angle/angle/out/macos/libGLESv2.dylib"
if [[ ! -f "$ANGLE" ]]; then echo "skipped: $ANGLE is not built (tools/build-angle.sh)"; exit 0; fi

NATIVE=build/native/macos-checks
cmake --preset macos -B "$NATIVE" >/dev/null
cmake --build "$NATIVE" --target apk-run apk-convert graphics-run >/dev/null
tools/build-framework-native.sh >/dev/null
tools/build-framework.sh >/dev/null
app=camerax-test
tools/build-camerax-test.sh >/dev/null
MINATO_GRANT_CAMERA=granted MINATO_ANGLE="$ANGLE" MINATO_SESSION_LAYERS=1 \
  python3 framework/tests/java_app_run.py --log "build/$app-check.log" "$app" \
  io.github.kisame76.minato.test.camerax android.app.Application build/art build/bionic/lib build/bionic/system \
  build/hwui/lib build/sources/icu/icu4c/source/stubdata/icudt75l.dat \
  "$NATIVE/importer/converter/apk-convert" "$NATIVE/graphics/tests/graphics-run" "build/$app-check" \
  build/framework-native/app_process64 build/framework/framework.jar build/framework-res/framework-res \
  "build/$app/$app.apk" "fixtures/expected/$app.logcat" 1290x2796@3,en-US
