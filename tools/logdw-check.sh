#!/usr/bin/env bash
# Runs the logd socket test on the Mac (framework/tests/java_app_run.py): builds apk-run and apk-convert for macOS into
# build/native/macos-app, and app_process with libandroid_runtime.so (incremental), framework.jar (about 10 s) and the
# app (seconds) every time, so it never tests an old binary; then starts logdw-test through app_process and compares
# its log with Android 15's, fixtures/expected/logdw-test.logcat (tools/android-reference.sh --app logdw-test): the
# answers of a datagram socket's connect to /dev/socket/logdw, of getpeername and of a packet's writev, stat's
# answer for the socket's path, a full datagram queue's answer to a sender that does not wait, where stderr goes, and
# the line of the packet itself, which reaches the log only through the socket.
# Needs tools/build-art.sh, tools/build-bionic.sh, tools/build-hwui.sh and tools/build-framework-res.sh first.
# Usage: tools/logdw-check.sh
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

app=logdw-test
package=io.github.kisame76.minato.test.logdw
tools/build-java-test-app.sh "$app" >/dev/null
python3 framework/tests/java_app_run.py "$app" "$package" "$package.LogdwApplication" build/art build/bionic/lib \
  build/bionic/system build/hwui/lib build/sources/icu/icu4c/source/stubdata/icudt75l.dat \
  "$NATIVE/importer/converter/apk-convert" "$NATIVE/runtime/apk-run" "build/$app-check" \
  build/framework-native/app_process64 build/framework/framework.jar build/framework-res/framework-res \
  "build/$app/$app.apk" "fixtures/expected/$app.logcat"
