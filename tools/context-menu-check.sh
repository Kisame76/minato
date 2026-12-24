#!/usr/bin/env bash
# Runs the context menu test (context-menu-test) on the Mac (framework/tests/java_app_run.py): builds apk-run and
# apk-convert for macOS into build/native/macos-app, app_process with libandroid_runtime.so (incremental),
# framework.jar and the app every time, then starts the app through app_process on the M4 plan's display and
# long-presses a list item at the place the app names in its "ready" line, a second after the start, as `input swipe`
# does on the AVD: the list's context menu shows as a popup at the touch with the item's info, and a back 1.5 s later
# closes it, as `input keyevent KEYCODE_BACK` there. Then the app shows a view's menu as a popup at a point, opens its
# submenu and selects in it, shows the menu as a dialog and selects, shows it once more and closes it, logging each
# change of its window's focus; then it binds instances of an isolated service,
# listens for cross-window blur and adds a screen recording callback. The log is compared with Android 15's
# (fixtures/expected/context-menu-test.logcat, from tools/android-reference.sh), whose AVD has cross-window blur: Minato
# has none, as an Android device without it, so its blur lines say false. Needs tools/build-art.sh,
# tools/build-bionic.sh, tools/build-hwui.sh and tools/build-framework-res.sh first. Usage: tools/context-menu-check.sh
set -euo pipefail
cd "$(dirname "$0")/.."

skipped=$(python3 graphics/tests/hwui_ready.py build/hwui/lib build/bionic/system)
if [[ -n "$skipped" ]]; then echo "$skipped"; exit 0; fi

NATIVE=build/native/macos-app
cmake --preset macos -B "$NATIVE" >/dev/null
cmake --build "$NATIVE" --target apk-run apk-convert >/dev/null
tools/build-framework-native.sh >/dev/null
tools/build-framework.sh >/dev/null

app=context-menu-test
tools/build-java-test-app.sh "$app" >/dev/null
point=$(sed -n 's/^I\/context-menu-test: ready: long press at \([0-9]*\),\([0-9]*\)$/\1:\2/p' \
  "fixtures/expected/$app.logcat")
python3 framework/tests/java_app_run.py \
  --lifecycle "start,swipe:$point:$point:1000,pause:1500,back" \
  --gap "blur enabled " --gap "blur listener true" --gap "blur listener false" \
  --once "I/$app: blur enabled false" --once "I/$app: blur listener false" \
  "$app" io.github.kisame76.minato.test.contextmenu android.app.Application \
  build/art build/bionic/lib build/bionic/system build/hwui/lib build/sources/icu/icu4c/source/stubdata/icudt75l.dat \
  "$NATIVE/importer/converter/apk-convert" "$NATIVE/runtime/apk-run" "build/$app-check" \
  build/framework-native/app_process64 build/framework/framework.jar build/framework-res/framework-res \
  "build/$app/$app.apk" "fixtures/expected/$app.logcat" 1290x2796@3,en-US
