#!/usr/bin/env bash
# Runs the platform modules test on the Mac (framework/tests/java_app_run.py): builds apk-run and apk-convert for macOS
# into build/native/macos-app, and app_process with libandroid_runtime.so (incremental), framework.jar (about 10 s) and
# the app (seconds) every time, so it never tests an old binary; then starts platform-modules-test through app_process
# and compares its log with Android 15's, fixtures/expected/platform-modules-test.logcat (tools/android-reference.sh
# --app platform-modules-test): for each of nineteen platform libraries (the ones android-walk-test finds different on
# the runtime), whether the app's module list holds it and from which folder, whether dlopen with RTLD_NOLOAD finds it
# by name and by its /system/lib64 path, what a plain dlopen from the app's namespace answers (opens, is not
# accessible, is not found), and whether /system/lib64/<name> is there. The lines of platform-modules-test-device (the
# module count, the full name of each module found, the loader's error texts) are shown beside Android's in
# build/android-reference/platform-modules-test-device.logcat.
# The lines where the runtime still differs from Android 15 are named known gaps in the script, by reason (a to d).
# Needs tools/build-art.sh, tools/build-bionic.sh, tools/build-hwui.sh and tools/build-framework-res.sh first.
# Usage: tools/platform-modules-check.sh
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

app=platform-modules-test
package=io.github.kisame76.minato.test.platformmodules
# Known gaps: a line of the app's that is exactly one of these (after "platform-modules-test: ") is left out of both
# logs (java_app_run.py --gap) until the runtime gives what Android 15 gives; the app still logs it. Each library has
# two entries, Android's line and the runtime's present line, so that a line that differs in any other way (a new
# difference, or a gap that closes only in part) is not left out and stays red; a line equal to Android's is left out
# with its twin and so is green.
known_gap=(
  # Runtime gap (a): libraries that Android 15's app process holds from /system/lib64 (the platform's own, which
  # the zygote loads) or from apex/com.android.conscrypt, and the runtime's holds not: the module list lacks them
  # and /system/lib64/<name> is absent. The app's name lookups (RTLD_NOLOAD, a plain dlopen) already answer as
  # Android's. Each library: Android's line, then the runtime's.
  "lib libc++.so: loaded yes folder system nolload no path-nolload no open not-found file file"
  "lib libc++.so: loaded no folder - nolload no path-nolload no open not-found file absent"
  "lib libandroidfw.so: loaded yes folder system nolload no path-nolload no open not-found file file"
  "lib libandroidfw.so: loaded no folder - nolload no path-nolload no open not-found file absent"
  "lib libutils.so: loaded yes folder system nolload no path-nolload no open not-found file file"
  "lib libutils.so: loaded no folder - nolload no path-nolload no open not-found file absent"
  "lib libbinder.so: loaded yes folder system nolload no path-nolload no open not-found file file"
  "lib libbinder.so: loaded no folder - nolload no path-nolload no open not-found file absent"
  "lib libui.so: loaded yes folder system nolload no path-nolload no open not-found file file"
  "lib libui.so: loaded no folder - nolload no path-nolload no open not-found file absent"
  "lib libgui.so: loaded yes folder system nolload no path-nolload no open not-found file file"
  "lib libgui.so: loaded no folder - nolload no path-nolload no open not-found file absent"
  "lib libgraphicsenv.so: loaded yes folder system nolload no path-nolload no open not-found file file"
  "lib libgraphicsenv.so: loaded no folder - nolload no path-nolload no open not-found file absent"
  "lib libvndksupport.so: loaded yes folder system nolload no path-nolload no open not-found file file"
  "lib libvndksupport.so: loaded no folder - nolload no path-nolload no open not-found file absent"
  "lib libssl.so: loaded yes folder apex-com.android.conscrypt nolload no path-nolload no open not-found file file"
  "lib libssl.so: loaded no folder - nolload no path-nolload no open not-found file absent"
  "lib libcrypto.so: loaded yes folder system nolload no path-nolload no open not-found file file"
  "lib libcrypto.so: loaded no folder - nolload no path-nolload no open not-found file absent"
  "lib libmedia.so: loaded yes folder system nolload no path-nolload no open not-found file file"
  "lib libmedia.so: loaded no folder - nolload no path-nolload no open not-found file absent"
  "lib libaudioclient.so: loaded yes folder system nolload no path-nolload no open not-found file file"
  "lib libaudioclient.so: loaded no folder - nolload no path-nolload no open not-found file absent"
  "lib libcamera_client.so: loaded yes folder system nolload no path-nolload no open not-found file file"
  "lib libcamera_client.so: loaded no folder - nolload no path-nolload no open not-found file absent"
  "lib libdebuggerd_client.so: loaded yes folder system nolload no path-nolload no open not-found file file"
  "lib libdebuggerd_client.so: loaded no folder - nolload no path-nolload no open not-found file absent"
  # Runtime gap (b): ICU's three libraries, which Android 15 loads from apex/com.android.i18n and the runtime from
  # apex/com.android.art.
  "lib libicu.so: loaded yes folder apex-com.android.i18n nolload yes path-nolload no open ok file absent"
  "lib libicu.so: loaded yes folder apex-com.android.art nolload yes path-nolload no open ok file absent"
  "lib libicuuc.so: loaded yes folder apex-com.android.i18n nolload yes path-nolload no open ok file absent"
  "lib libicuuc.so: loaded yes folder apex-com.android.art nolload yes path-nolload no open ok file absent"
  "lib libicui18n.so: loaded yes folder apex-com.android.i18n nolload yes path-nolload no open ok file absent"
  "lib libicui18n.so: loaded yes folder apex-com.android.art nolload yes path-nolload no open ok file absent"
  # Runtime gap (c): libbase, which Android 15 loads from /system/lib64 and the runtime from apex/com.android.art.
  "lib libbase.so: loaded yes folder system nolload no path-nolload no open not-found file file"
  "lib libbase.so: loaded yes folder apex-com.android.art nolload no path-nolload no open not-found file file"
  # Runtime gap (d): /system/lib64/libneuralnetworks.so, a file on the runtime and absent on Android 15, whose library
  # is its APEX's. Neither process holds it before the app opens it, since both lists mark it nopreload.
  "lib libneuralnetworks.so: loaded no folder - nolload no path-nolload no open ok file absent"
  "lib libneuralnetworks.so: loaded no folder - nolload no path-nolload no open ok file file"
)
gaps=()
for line in "${known_gap[@]}"; do gaps+=(--gap "$line"); done
tools/build-java-test-app.sh "$app" >/dev/null
python3 framework/tests/java_app_run.py "${gaps[@]}" "$app" "$package" "$package.PlatformModulesApplication" \
  build/art build/bionic/lib build/bionic/system build/hwui/lib build/sources/icu/icu4c/source/stubdata/icudt75l.dat \
  "$NATIVE/importer/converter/apk-convert" "$NATIVE/runtime/apk-run" "build/$app-check" \
  build/framework-native/app_process64 build/framework/framework.jar build/framework-res/framework-res \
  "build/$app/$app.apk" "fixtures/expected/$app.logcat"
