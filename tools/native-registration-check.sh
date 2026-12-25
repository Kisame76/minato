#!/usr/bin/env bash
# Checks that every native method of framework.jar's classes and the boot jars is bound in a real app start: builds
# apk-run and apk-convert for macOS into build/native/macos-app, app_process with libandroid_runtime.so (incremental),
# framework.jar and context-test, starts context-test twice over the same data as context-check does
# (framework/tests/java_app_run.py --restart, its expected log holds both starts) with ART's -verbose:jni, which
# logs each method a library's RegisterNatives binds, and then tools/native_registrations.py compares the jars' natives
# with those lines and the guest libraries' exported Java_* names. A native that is neither throws
# UnsatisfiedLinkError at its first call, an Error that an app's catch (Exception e) does not hold; the check fails on
# one that framework/unregistered-natives.txt does not list with its why, and on a listed one that is bound now.
# Needs tools/build-art.sh, tools/build-bionic.sh, tools/build-hwui.sh and tools/build-framework-res.sh first.
# Usage: tools/native-registration-check.sh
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
app=context-test
tools/build-java-test-app.sh "$app" >/dev/null

WORK=build/native-registration-check
rm -rf "$WORK"
mkdir -p "$WORK"
failed=0
# The start's own comparison with Android's log runs as in context-check; its log is the registrations' source.
python3 framework/tests/java_app_run.py --restart --log "$WORK/start.log" \
  --env "MINATO_MEASURE_ART_OPTIONS=-verbose:jni" \
  "$app" io.github.kisame76.minato.test.context io.github.kisame76.minato.test.context.ContextApplication build/art \
  build/bionic/lib build/bionic/system build/hwui/lib build/sources/icu/icu4c/source/stubdata/icudt75l.dat \
  "$NATIVE/importer/converter/apk-convert" "$NATIVE/runtime/apk-run" "$WORK/run" build/framework-native/app_process64 \
  build/framework/framework.jar build/framework-res/framework-res "build/$app/$app.apk" "fixtures/expected/$app.logcat" \
  || failed=1
python3 tools/native_registrations.py "$WORK/start.log" framework/unregistered-natives.txt \
  --jar build/art/java/all-classes.jar build/framework/classes.jar \
  --library build/art/lib/*.so build/hwui/lib/*.so build/framework-native/*.so || failed=1
exit "$failed"
