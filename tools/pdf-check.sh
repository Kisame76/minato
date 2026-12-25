#!/usr/bin/env bash
# Runs pdf-test on the Mac (framework/tests/java_app_run.py): builds graphics-run (apk-run with graphics/host's
# providers, whose PDF documents the runtime's pdf call reads) and apk-convert for macOS into build/native/macos-app,
# and app_process with libandroid_runtime.so and libpdfclient.so (incremental), framework.jar and the app every time,
# then starts the app through app_process in a session on the M4 plan's display and compares its log with Android
# 15's (fixtures/expected/pdf-test.logcat, from tools/android-reference.sh --app pdf-test): android.graphics.pdf's
# PdfRenderer over the runtime's pdf call opens, measures and renders the PDFs of the app's
# assets (tools/make-pdf-fixtures.py), refuses a locked one without its password, a file that is no PDF and a pipe,
# and keeps Android's rules for pages, clips, matrices and render modes.
# Needs tools/build-art.sh, tools/build-bionic.sh, tools/build-hwui.sh and tools/build-framework-res.sh first.
# Usage: tools/pdf-check.sh
set -euo pipefail
cd "$(dirname "$0")/.."

skipped=$(python3 graphics/tests/hwui_ready.py build/hwui/lib build/bionic/system)
if [[ -n "$skipped" ]]; then echo "$skipped"; exit 0; fi

NATIVE=build/native/macos-app
cmake --preset macos -B "$NATIVE" >/dev/null
cmake --build "$NATIVE" --target graphics-run apk-convert >/dev/null
tools/build-framework-native.sh >/dev/null
tools/build-framework.sh >/dev/null
tools/build-java-test-app.sh pdf-test >/dev/null

python3 framework/tests/java_app_run.py --lifecycle start \
  pdf-test io.github.kisame76.minato.test.pdf io.github.kisame76.minato.test.pdf.PdfTestApplication \
  build/art build/bionic/lib build/bionic/system build/hwui/lib build/sources/icu/icu4c/source/stubdata/icudt75l.dat \
  "$NATIVE/importer/converter/apk-convert" "$NATIVE/graphics/tests/graphics-run" build/pdf-check \
  build/framework-native/app_process64 build/framework/framework.jar build/framework-res/framework-res \
  build/pdf-test/pdf-test.apk fixtures/expected/pdf-test.logcat 1290x2796@3,en-US
