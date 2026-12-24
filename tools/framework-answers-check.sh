#!/usr/bin/env bash
# Runs the test of framework members whose base bodies threw or that were missing on the Mac
# (framework/tests/java_app_run.py): builds apk-run and apk-convert for macOS into build/native/macos-app, and
# app_process with libandroid_runtime.so (incremental), framework.jar (about 10 s) and framework-answers-test (seconds)
# every time, so it never tests an old binary; then starts the app in a session, whose launcher activity resumes, and
# compares its log with Android 15's on apk-runner-35 (fixtures/expected/framework-answers-test.logcat, from
# tools/android-reference.sh --app framework-answers-test): the package manager's answers about a package, its
# properties, MIME groups, enabled settings, manifest parser, launch sender and checksums; device and window contexts,
# isolated and per-user binds, service groups, content URI permissions and sticky broadcasts; a window's transition
# manager; Process' uid tests, names and CPU time; Binder's work source; SurfaceView's HDR headroom, transaction and
# host token.
# Needs tools/build-art.sh, tools/build-bionic.sh, tools/build-hwui.sh and tools/build-framework-res.sh first.
# Usage: tools/framework-answers-check.sh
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
tools/build-java-test-app.sh framework-answers-test >/dev/null
# The app starts with its signers.json, as the library writes it at the import: the archived-package answer needs it.
swift build --package-path importer/APKKit --product apk-inspect >/dev/null
INSPECT="$(swift build --package-path importer/APKKit --show-bin-path)/apk-inspect"

python3 framework/tests/java_app_run.py --lifecycle start --apk-inspect "$INSPECT" \
  --never "Unwritten: android.app.ContextImpl.sendStickyBroadcast" \
  --never "Unwritten: android.app.ContextImpl.removeStickyBroadcast" \
  --never "Unwritten: android.app.IActivityManager.broadcastIntentWithFeature" \
  framework-answers-test io.github.kisame76.minato.test.frameworkanswers \
  io.github.kisame76.minato.test.frameworkanswers.AnswersApplication build/art \
  build/bionic/lib build/bionic/system build/hwui/lib build/sources/icu/icu4c/source/stubdata/icudt75l.dat \
  "$NATIVE/importer/converter/apk-convert" "$NATIVE/runtime/apk-run" build/framework-answers-check \
  build/framework-native/app_process64 build/framework/framework.jar build/framework-res/framework-res \
  build/framework-answers-test/framework-answers-test.apk fixtures/expected/framework-answers-test.logcat \
  1290x2796@3,en-US
