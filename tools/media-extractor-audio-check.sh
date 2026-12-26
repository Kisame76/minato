#!/usr/bin/env bash
# Runs the test of MediaExtractor on MP3, FLAC and WAV files on the Mac (framework/tests/java_app_run.py): builds
# apk-run, apk-convert and graphics-run for macOS into build/native/macos-checks, and app_process with
# libandroid_runtime.so (incremental), framework.jar and the app every time, so it never tests an old binary; then
# media-extractor-audio-test against Android 15's log (fixtures/expected/media-extractor-audio-test.logcat, from
# tools/android-reference.sh --app media-extractor-audio-test): the files' track formats, metrics, samples and seeks
# through descriptors and MediaDataSources, of files that the app changes, cuts and builds too, and some decoded by
# MediaCodec. libmediandk's readers (runtime/android/audio_reader.cpp) read them.
# Needs tools/build-art.sh, tools/build-bionic.sh, tools/build-hwui.sh and tools/build-framework-res.sh first.
# Usage: tools/media-extractor-audio-check.sh
set -euo pipefail
cd "$(dirname "$0")/.."

skipped=$(python3 graphics/tests/hwui_ready.py build/hwui/lib build/bionic/system)
if [[ -n "$skipped" ]]; then echo "$skipped"; exit 0; fi

NATIVE=build/native/macos-checks
cmake --preset macos -B "$NATIVE" >/dev/null
cmake --build "$NATIVE" --target apk-run apk-convert graphics-run >/dev/null
tools/build-framework-native.sh >/dev/null
tools/build-framework.sh >/dev/null
tools/build-java-test-app.sh media-extractor-audio-test >/dev/null
app=media-extractor-audio-test
python3 framework/tests/java_app_run.py "$app" io.github.kisame76.minato.test.mediaextractoraudio \
  io.github.kisame76.minato.test.mediaextractoraudio.ExtractorAudioApplication build/art build/bionic/lib \
  build/bionic/system build/hwui/lib build/sources/icu/icu4c/source/stubdata/icudt75l.dat \
  "$NATIVE/importer/converter/apk-convert" "$NATIVE/graphics/tests/graphics-run" "build/$app-check" \
  build/framework-native/app_process64 build/framework/framework.jar build/framework-res/framework-res \
  "build/$app/$app.apk" fixtures/expected/$app.logcat
