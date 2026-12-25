#!/usr/bin/env bash
# Runs security-state-test (android.os.SecurityStateManager) on the Mac (framework/tests/java_app_run.py): builds
# apk-run and apk-convert for macOS into build/native/macos-app, app_process with libandroid_runtime.so (incremental),
# framework.jar and the app every time, then starts the app through app_process and compares its log with Android
# 15's (fixtures/expected/security-state-test.logcat, from tools/android-reference.sh): the global security state's
# keys and values, the system's patch level against Build.VERSION.SECURITY_PATCH and the kernel version against
# os.version. Two deliberate deviations, left out of the comparison (--gap) and checked for Minato's own answer
# (--once): Minato has no module metadata package, whose version is "" where the emulator image has "15", and its
# WebView provider is a phone's com.google.android.webview, at the emulator's WebView version, where the emulator
# image has com.android.webview. Needs tools/build-art.sh, tools/build-bionic.sh, tools/build-hwui.sh and
# tools/build-framework-res.sh first.
# Usage: tools/security-state-check.sh
set -euo pipefail
cd "$(dirname "$0")/.."

skipped=$(python3 graphics/tests/hwui_ready.py build/hwui/lib build/bionic/system)
if [[ -n "$skipped" ]]; then echo "$skipped"; exit 0; fi

NATIVE=build/native/macos-app
cmake --preset macos -B "$NATIVE" >/dev/null
cmake --build "$NATIVE" --target apk-run apk-convert >/dev/null
tools/build-framework-native.sh >/dev/null
tools/build-framework.sh >/dev/null

app=security-state-test
keys="com.android.modulemetadata, com.google.android.webview, kernel_version, system_spl, vendor_spl"
tools/build-java-test-app.sh "$app" >/dev/null
python3 framework/tests/java_app_run.py \
  --gap "keys: " --gap "value com." \
  --once "I/$app: keys: [$keys]" \
  --once "I/$app: value com.android.modulemetadata: \"\"" \
  --once "I/$app: value com.google.android.webview: \"124.0.6367.219\"" \
  --lifecycle start "$app" io.github.kisame76.minato.test.securitystate \
  io.github.kisame76.minato.test.securitystate.StateApplication \
  build/art build/bionic/lib build/bionic/system build/hwui/lib build/sources/icu/icu4c/source/stubdata/icudt75l.dat \
  "$NATIVE/importer/converter/apk-convert" "$NATIVE/runtime/apk-run" "build/$app-check" \
  build/framework-native/app_process64 build/framework/framework.jar build/framework-res/framework-res \
  "build/$app/$app.apk" "fixtures/expected/$app.logcat" 1290x2796@3,en-US
