#!/usr/bin/env bash
# Runs the ELF self-parse test on the Mac (framework/tests/java_app_run.py) in both forms of its library: extracted
# (elf-self-parse-test, named below /data/app) and stored in the APK (elf-self-parse-test-stored, "base.apk!/..."):
# builds apk-run and apk-convert for macOS into build/native/macos-app, and app_process with libandroid_runtime.so
# (incremental), framework.jar (about 10 s) and both apps (seconds) every time, so it never tests an old binary; then
# starts each through app_process and compares its log with Android 15's, fixtures/expected/<app>.logcat
# (tools/android-reference.sh --app <app>): for libc, libm, libdl, liblog and the app's own library, the name
# dl_iterate_phdr, dladdr and /proc/self/maps give, the ELF header from the file and through process_vm_readv, the
# dynamic section and a known symbol through the GNU and the SysV hash table.
# Needs tools/build-art.sh, tools/build-bionic.sh, tools/build-hwui.sh and tools/build-framework-res.sh first.
# Usage: tools/elf-self-parse-check.sh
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
status=0
for app in elf-self-parse-test elf-self-parse-test-stored; do
  package=io.github.kisame76.minato.test.elfselfparse
  [[ $app == *-stored ]] && package=$package.stored
  tools/build-java-test-app.sh "$app" >/dev/null
  python3 framework/tests/java_app_run.py "$app" "$package" \
    io.github.kisame76.minato.test.elfselfparse.ElfSelfParseApplication build/art build/bionic/lib \
    build/bionic/system build/hwui/lib build/sources/icu/icu4c/source/stubdata/icudt75l.dat \
    "$NATIVE/importer/converter/apk-convert" "$NATIVE/runtime/apk-run" "build/$app-check" \
    build/framework-native/app_process64 build/framework/framework.jar build/framework-res/framework-res \
    "build/$app/$app.apk" "fixtures/expected/$app.logcat" || status=1
done
exit $status
