#!/usr/bin/env bash
# Runs absent-modules-test on the Mac (framework/tests/java_app_run.py): builds apk-run and apk-convert for macOS into
# build/native/macos-app, app_process with libandroid_runtime.so (incremental), framework.jar and the app every time,
# then starts the app through app_process and compares its log with Android 15's
# (fixtures/expected/absent-modules-test.logcat, from tools/android-reference.sh). The test asks what an app sees of
# two Mainline modules Minato reports as absent, as on a phone without them: Ad Services (its SDK extension version,
# its classes and package) and Health Connect (its service, its controller package, its permissions and their
# group). Those lines are the deliberate deviations: left out of the comparison (--gap) and checked for Minato's own
# answer (--once); the rest must be Android's. Needs tools/build-art.sh, tools/build-bionic.sh, tools/build-hwui.sh
# and tools/build-framework-res.sh first.
# Usage: tools/absent-modules-check.sh
set -euo pipefail
cd "$(dirname "$0")/.."

skipped=$(python3 graphics/tests/hwui_ready.py build/hwui/lib build/bionic/system)
if [[ -n "$skipped" ]]; then echo "$skipped"; exit 0; fi

NATIVE=build/native/macos-app
cmake --preset macos -B "$NATIVE" >/dev/null
cmake --build "$NATIVE" --target apk-run apk-convert >/dev/null
tools/build-framework-native.sh >/dev/null
tools/build-framework.sh >/dev/null

app=absent-modules-test
tools/build-java-test-app.sh "$app" >/dev/null
missing='throws android.content.pm.PackageManager$NameNotFoundException'
python3 framework/tests/java_app_run.py \
  --gap "ad services version: " --gap "ad services topics class: " --gap "ad services common class: " \
  --gap "package com.android.adservices.api: " --gap "health connect service: " \
  --gap "package com.android.healthconnect.controller: " --gap "health permissions intent: " \
  --gap "health permission READ_STEPS: " --gap "health permission group: " \
  --once "I/$app: ad services version: 0" \
  --once "I/$app: ad services topics class: absent" \
  --once "I/$app: ad services common class: absent" \
  --once "I/$app: package com.android.adservices.api: $missing" \
  --once "I/$app: health connect service: absent" \
  --once "I/$app: package com.android.healthconnect.controller: $missing" \
  --once "I/$app: health permissions intent: 0" \
  --once "I/$app: health permission READ_STEPS: $missing" \
  --once "I/$app: health permission group: $missing" \
  --lifecycle start "$app" io.github.kisame76.minato.test.absentmodules \
  io.github.kisame76.minato.test.absentmodules.ModulesApplication \
  build/art build/bionic/lib build/bionic/system build/hwui/lib build/sources/icu/icu4c/source/stubdata/icudt75l.dat \
  "$NATIVE/importer/converter/apk-convert" "$NATIVE/runtime/apk-run" "build/$app-check" \
  build/framework-native/app_process64 build/framework/framework.jar build/framework-res/framework-res \
  "build/$app/$app.apk" "fixtures/expected/$app.logcat" 1290x2796@3,en-US
