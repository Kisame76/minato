#!/usr/bin/env bash
# Runs the test of MediaRecorder's audio recording on the Mac (framework/tests/java_app_run.py): media-recorder-test,
# whose app has no RECORD_AUDIO grant, and its twin media-recorder-test-granted, which the runtime holds a grant for
# (MINATO_GRANT_MICROPHONE) and whose microphone hears a 440 Hz tone (MINATO_AUDIO_INPUT_FILE, a WAV file made here)
# from 600 ms after its open on (MINATO_AUDIO_INPUT_DELAY_MS), as an iPhone's takes its time.
# It builds apk-run and apk-convert for macOS into build/native/macos-app (or $NATIVE), and app_process with
# libandroid_runtime.so, framework.jar and the two apps every time, then compares each log with Android 15's on
# apk-runner-35 (fixtures/expected/media-recorder-test.logcat and media-recorder-test-granted.logcat, from
# tools/android-reference.sh --app): the sequence that records a second to an MPEG-4 file, and each call out of its
# order or with a wrong argument.
# Needs tools/build-art.sh, tools/build-bionic.sh, tools/build-hwui.sh and tools/build-framework-res.sh first.
# Usage: tools/media-recorder-check.sh
set -euo pipefail
cd "$(dirname "$0")/.."

skipped=$(python3 graphics/tests/hwui_ready.py build/hwui/lib build/bionic/system)
if [[ -n "$skipped" ]]; then echo "$skipped"; exit 0; fi

NATIVE=${NATIVE:-build/native/macos-app}
BIONIC=${BIONIC:-build/bionic}
cmake --preset macos -B "$NATIVE" >/dev/null
cmake --build "$NATIVE" --target apk-run apk-convert >/dev/null
tools/build-framework-native.sh >/dev/null
tools/build-framework.sh >/dev/null
tools/build-java-test-app.sh media-recorder-test >/dev/null
tools/build-java-test-app.sh media-recorder-test-granted >/dev/null

mkdir -p build/media-recorder-check
python3 -I - build/media-recorder-check/tone.wav <<'PY'
import math, struct, sys, wave
with wave.open(sys.argv[1], "wb") as out:
    out.setnchannels(1)
    out.setsampwidth(2)
    out.setframerate(44100)
    tone = (int(12000 * math.sin(2 * math.pi * 440 * n / 44100)) for n in range(3 * 44100))
    out.writeframes(b"".join(struct.pack("<h", sample) for sample in tone))
PY

run() {  # run <app> <package> <expected>
  python3 framework/tests/java_app_run.py "$1" "$2" io.github.kisame76.minato.test.mediarecorder.RecorderApplication \
    build/art "$BIONIC/lib" "$BIONIC/system" build/hwui/lib build/sources/icu/icu4c/source/stubdata/icudt75l.dat \
    "$NATIVE/importer/converter/apk-convert" "$NATIVE/runtime/apk-run" "build/media-recorder-check/$1" \
    build/framework-native/app_process64 build/framework/framework.jar build/framework-res/framework-res \
    "build/$1/$1.apk" "$3"
}

run media-recorder-test io.github.kisame76.minato.test.mediarecorder fixtures/expected/media-recorder-test.logcat
MINATO_GRANT_MICROPHONE=granted MINATO_AUDIO_INPUT_FILE=build/media-recorder-check/tone.wav \
  MINATO_AUDIO_INPUT_DELAY_MS=600 run media-recorder-test-granted io.github.kisame76.minato.test.mediarecordergranted \
  fixtures/expected/media-recorder-test-granted.logcat
echo "media-recorder-check ok"
