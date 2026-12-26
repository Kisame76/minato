#!/usr/bin/env bash
# Runs obb-mount-test (StorageManager's and libandroid's OBB mounts) on the Mac (framework/tests/java_app_run.py):
# builds apk-run and apk-convert for macOS into build/native/macos-app, app_process with libandroid_runtime.so
# (incremental), framework.jar and the app every time, then starts the app and compares its log with Android 15's
# (fixtures/expected/obb-mount-test.logcat, from tools/android-reference.sh): a Java listener hears, later and on the
# main thread, ERROR_COULD_NOT_MOUNT for an OBB of the app's own package that is no FAT image and
# ERROR_PERMISSION_DENIED for one of another package; what throws; no listener call for a key, a file without a footer,
# a missing file or an unmount; nothing mounted; libandroid's manager, whose mounts never call back, as on Android 15.
# Needs tools/build-art.sh, tools/build-bionic.sh (libandroid.so), tools/build-hwui.sh and tools/build-framework-res.sh
# first.
# Usage: tools/obb-mount-check.sh
set -euo pipefail
cd "$(dirname "$0")/.."

# Every app process registers hwui's natives and loads the fonts of bionic's /system (ADR-0043 test 2): shared
# builds, which this check does not make, so it stops while graphics/tests/hwui_ready.py says one is not ready.
skipped=$(python3 graphics/tests/hwui_ready.py build/hwui/lib build/bionic/system)
if [[ -n "$skipped" ]]; then echo "$skipped"; exit 0; fi

NATIVE=build/native/macos-app
cmake --preset macos -B "$NATIVE" >/dev/null
cmake --build "$NATIVE" --target apk-run apk-convert >/dev/null
tools/build-framework-native.sh >/dev/null
tools/build-framework.sh >/dev/null

app=obb-mount-test
tools/build-java-test-app.sh "$app" >/dev/null
python3 framework/tests/java_app_run.py \
  --lifecycle start "$app" io.github.kisame76.minato.test.obbmount \
  io.github.kisame76.minato.test.obbmount.ObbMountApplication \
  build/art build/bionic/lib build/bionic/system build/hwui/lib build/sources/icu/icu4c/source/stubdata/icudt75l.dat \
  "$NATIVE/importer/converter/apk-convert" "$NATIVE/runtime/apk-run" "build/$app-check" \
  build/framework-native/app_process64 build/framework/framework.jar build/framework-res/framework-res \
  "build/$app/$app.apk" "fixtures/expected/$app.logcat" 1290x2796@3,en-US
