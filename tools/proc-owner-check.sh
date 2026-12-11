#!/usr/bin/env bash
# Runs the test of who owns an app's own /proc entries on the Mac (framework/tests/java_app_run.py), for the three
# builds of proc-owner-test: a release app, a debuggable one and one the shell may profile (<profileable
# android:shell="true">). Builds apk-run and apk-convert for macOS into build/native/macos-app, and app_process with
# libandroid_runtime.so (incremental), framework.jar (about 10 s) and the three apps (seconds) every time, so it never
# tests an old binary; then starts each through app_process and compares its log with Android 15's,
# fixtures/expected/<app>.logcat (tools/android-reference.sh --app <app>): the process's dumpable flag, and the owner,
# mode, access and open of its /proc entries, before and after PR_SET_DUMPABLE.
# The release app's log must be Android's as it is; the debuggable and profileable runs leave the lines of the
# entries in known_gap (below) out of both logs (java_app_run.py --gap).
# Needs tools/build-art.sh, tools/build-bionic.sh, tools/build-hwui.sh and tools/build-framework-res.sh first.
# Usage: tools/proc-owner-check.sh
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

# known gap: served for debuggable/profileable apps on Android, absent here. A dumpable app opens these entries of
# /proc/self on Android; the runtime has no contents for them, so they stay absent (ENOENT) at dumpable 1 and the two
# dumpable runs leave these lines out of both logs. At dumpable 0 they are root's and refused, as on Android, and the
# release app's run compares them.
known_gap=(personality syscall stack pagemap io mountstats mem)

package=io.github.kisame76.minato.test.procowner
status=0
for app in proc-owner-test proc-owner-test-debuggable proc-owner-test-profileable; do
  tools/build-java-test-app.sh "$app" >/dev/null
  id=$package
  gaps=()
  if [[ $app == proc-owner-test-debuggable || $app == proc-owner-test-profileable ]]; then
    id=$package.${app##*-}
    for name in "${known_gap[@]}"; do gaps+=(--gap "/proc/self/$name: "); done
  fi
  python3 framework/tests/java_app_run.py ${gaps[@]+"${gaps[@]}"} "$app" "$id" "$package.ProcOwnerApplication" \
    build/art build/bionic/lib \
    build/bionic/system build/hwui/lib build/sources/icu/icu4c/source/stubdata/icudt75l.dat \
    "$NATIVE/importer/converter/apk-convert" "$NATIVE/runtime/apk-run" "build/$app-check/run" \
    build/framework-native/app_process64 build/framework/framework.jar build/framework-res/framework-res \
    "build/$app/$app.apk" "fixtures/expected/$app.logcat" || status=1
done
exit $status
