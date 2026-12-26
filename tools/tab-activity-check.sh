#!/usr/bin/env bash
# Runs tab-activity-test on the Mac (framework/tests/java_app_run.py): builds apk-run and apk-convert for macOS into
# build/native/macos-app, and app_process with libandroid_runtime.so (incremental), framework.jar (about 10 s) and
# tab-activity-test (seconds) every time, so it never tests an old binary; then starts tab-activity-test through
# app_process in a session on the M4 plan's display, as tools/activity-flow-check.sh does, and compares its log with
# Android 15's (fixtures/expected/tab-activity-test.logcat, from tools/android-reference.sh --app tab-activity-test):
# a TabActivity whose two tabs are child activities that LocalActivityManager starts in the app's process, each
# child's lifecycle in the group's order through two tab switches, AndroidCharacter's answers (its natives over ICU),
# SliceManager's for an app without slices, a child's start for a result, whose result comes back into the child, and
# its dialog in the group's window, two relaunches for the orientations the app asks for (apk-run turns its window)
# and one for its recreate, each with the group's saved state and the children's retained objects, and apk-run's back
# step 10 s after the start, which reaches the current tab's child and nothing else: the child's finish a second
# later ends the group. The back comes after the group's "ready: back" and long before the group's fallback, which
# finishes the child 30 s after that line when no back came (a back 30 s after the start raced it).
# Needs tools/build-art.sh, tools/build-bionic.sh, tools/build-hwui.sh and tools/build-framework-res.sh first.
# Usage: tools/tab-activity-check.sh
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
tools/build-java-test-app.sh tab-activity-test >/dev/null

python3 framework/tests/java_app_run.py --lifecycle start,pause:10000,back \
  tab-activity-test io.github.kisame76.minato.test.tabactivity \
  io.github.kisame76.minato.test.tabactivity.TabsApplication build/art build/bionic/lib build/bionic/system \
  build/hwui/lib build/sources/icu/icu4c/source/stubdata/icudt75l.dat "$NATIVE/importer/converter/apk-convert" \
  "$NATIVE/runtime/apk-run" build/tab-activity-check build/framework-native/app_process64 \
  build/framework/framework.jar build/framework-res/framework-res build/tab-activity-test/tab-activity-test.apk \
  fixtures/expected/tab-activity-test.logcat 1290x2796@3,en-US
