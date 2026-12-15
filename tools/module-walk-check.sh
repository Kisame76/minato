#!/usr/bin/env bash
# Runs the module walk test on the Mac (framework/tests/java_app_run.py): builds apk-run and apk-convert for macOS into
# build/native/macos-app, and app_process with libandroid_runtime.so (incremental), framework.jar (about 10 s) and the
# app (seconds) every time, so it never tests an old binary; then starts module-walk-test through app_process and
# compares its log with Android 15's, fixtures/expected/module-walk-test.logcat (tools/android-reference.sh --app
# module-walk-test): what dl_iterate_phdr lists of the program, linker64, the vdso, libc, libdl, libm, liblog,
# libsigchain, libart and the app's library and what their dynamic sections hold; AT_BASE, AT_SYSINFO_EHDR, the
# program's DT_DEBUG, r_debug and its link_map list; dlsym of _r_debug and dladdr; which module gives the app sigaction
# and signal; a SIGSEGV the app recovers from under its own handler; and /proc/self/maps' line at linker64's base.
# Needs tools/build-art.sh, tools/build-bionic.sh, tools/build-hwui.sh and tools/build-framework-res.sh first.
# Usage: tools/module-walk-check.sh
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

app=module-walk-test
package=io.github.kisame76.minato.test.modulewalk
tools/build-java-test-app.sh "$app" >/dev/null
python3 framework/tests/java_app_run.py "$app" "$package" "$package.ModuleWalkApplication" build/art build/bionic/lib \
  build/bionic/system build/hwui/lib build/sources/icu/icu4c/source/stubdata/icudt75l.dat \
  "$NATIVE/importer/converter/apk-convert" "$NATIVE/runtime/apk-run" "build/$app-check" \
  build/framework-native/app_process64 build/framework/framework.jar build/framework-res/framework-res \
  "build/$app/$app.apk" "fixtures/expected/$app.logcat"
