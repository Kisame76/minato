#!/usr/bin/env bash
# Runs ADR-0069 step 1's test on the Mac (framework/tests/java_app_run.py): builds apk-run and apk-convert for macOS
# into build/native/macos-app, and app_process with libandroid_runtime.so (incremental), framework.jar (about 10 s)
# and native-jni-ime-test (seconds) every time, so it never tests an old binary; then starts native-jni-ime-test, a
# NativeActivity, through app_process in a session on the M4 plan's display, the iPhone 15 Pro Max's 1290 x 2796 px at
# scale 3 in en-US, as the Java path of ADR-0069 starts every NativeActivity app. The app opens the soft keyboard
# through JNI from its activity object (fixtures/java/native-jni-ime-test); the host plays the keyboard as apk-run's
# text: steps, the calls the Android reference's fixture input method makes (commits of h, H, hi and é, a delete of
# one character, the DEL and ENTER keys, a commit of a new line and the Go action), then B and DEL as the AVD's
# `input keyevent` sends them (apk-run's key: steps, the virtual keyboard's). The log is compared with
# fixtures/expected/native-jni-ime-test.logcat, the Android 15 emulator's (tools/android-reference.sh --app
# native-jni-ime-test), through the keys of the input queue (ADR-0069 step 3) to the app's finish. Its window must be
# drawn: only the app draws it, by the CPU on the ANativeWindow of the surface that NativeActivity takes, as the decor
# view draws nothing there. Then activity-test, func-name-test and glue-background-test run on the Java path too
# (below).
# Needs tools/build-art.sh, tools/build-bionic.sh, tools/build-hwui.sh and tools/build-framework-res.sh first.
# Usage: tools/native-activity-check.sh
# Every app process registers hwui's natives and loads the fonts of bionic's /system (ADR-0043 test 2): shared
# builds, which this check does not make, so it stops while graphics/tests/hwui_ready.py says one is not ready.
set -euo pipefail
cd "$(dirname "$0")/.."

skipped=$(python3 graphics/tests/hwui_ready.py build/hwui/lib build/bionic/system)
if [[ -n "$skipped" ]]; then echo "$skipped"; exit 0; fi

NATIVE=build/native/macos-app
cmake --preset macos -B "$NATIVE" >/dev/null
cmake --build "$NATIVE" --target apk-run apk-convert >/dev/null
tools/build-framework-native.sh >/dev/null
tools/build-framework.sh >/dev/null
tools/build-java-test-app.sh native-jni-ime-test >/dev/null

steps=start,text:0:1:0:h,text:0:1:0:H,text:0:1:0:hi,text:0:1:0:é,text:3:1:0:,text:7:67:0:,text:7:66:0:
steps+=,text:0:1:0:$'\n',text:6:2:0:,key:30,key:67
python3 framework/tests/java_app_run.py --drawn --lifecycle "$steps" \
  native-jni-ime-test io.github.kisame76.minato.test.nativejniime android.app.Application \
  build/art build/bionic/lib build/bionic/system build/hwui/lib build/sources/icu/icu4c/source/stubdata/icudt75l.dat \
  "$NATIVE/importer/converter/apk-convert" "$NATIVE/runtime/apk-run" build/native-activity-check \
  build/framework-native/app_process64 build/framework/framework.jar build/framework-res/framework-res \
  build/native-jni-ime-test/native-jni-ime-test.apk fixtures/expected/native-jni-ime-test.logcat 1290x2796@3,en-US

# activity-test (ADR-0028 test 3), a NativeActivity on native_app_glue, on the Java path (ADR-0069 step 3): its
# lifecycle with the session's background and foreground, its paths, VM, assets, configuration, window and finish
# must be Android 15's (fixtures/expected/activity-test.logcat), as on activity-host.
tools/build-fixtures.sh >/dev/null
python3 framework/tests/java_app_run.py --lifecycle start,background,foreground --until 'android_main returns' \
  activity-test io.github.kisame76.minato.test.activity android.app.Application \
  build/art build/bionic/lib build/bionic/system build/hwui/lib build/sources/icu/icu4c/source/stubdata/icudt75l.dat \
  "$NATIVE/importer/converter/apk-convert" "$NATIVE/runtime/apk-run" build/native-activity-check \
  build/framework-native/app_process64 build/framework/framework.jar build/framework-res/framework-res \
  build/fixtures/apks/activity-test.apk fixtures/expected/activity-test.logcat 1290x2796@3,en-US

# func-name-test (ADR-0069 step 4a), a NativeActivity without Java code whose manifest names its entry
# (android.app.func_name), on the Java path: NativeActivity must call that entry, not Android's default, which the
# library has too, and its lifecycle to its own finish must be Android 15's (fixtures/expected/func-name-test.logcat).
python3 framework/tests/java_app_run.py \
  func-name-test io.github.kisame76.minato.test.funcname android.app.Application \
  build/art build/bionic/lib build/bionic/system build/hwui/lib build/sources/icu/icu4c/source/stubdata/icudt75l.dat \
  "$NATIVE/importer/converter/apk-convert" "$NATIVE/runtime/apk-run" build/native-activity-check \
  build/framework-native/app_process64 build/framework/framework.jar build/framework-res/framework-res \
  build/fixtures/apks/func-name-test.apk fixtures/expected/func-name-test.logcat 1290x2796@3,en-US

# glue-background-test (ADR-0069 step 4a), an AChoreographer render loop on native_app_glue, on the Java path: it
# draws while it holds a window, and the background (with apk-run's vsync answered there, --background-vsync) must
# take its window before APP_CMD_STOP, so that it posts no frame while stopped, as on Android 15
# (fixtures/expected/glue-background-test.logcat).
python3 framework/tests/java_app_run.py --lifecycle start,pause:1500,background,pause:2000,foreground \
  --until 'android_main returns' \
  glue-background-test io.github.kisame76.minato.test.gluebackground android.app.Application \
  build/art build/bionic/lib build/bionic/system build/hwui/lib build/sources/icu/icu4c/source/stubdata/icudt75l.dat \
  "$NATIVE/importer/converter/apk-convert" "$NATIVE/runtime/apk-run" build/native-activity-check \
  build/framework-native/app_process64 build/framework/framework.jar build/framework-res/framework-res \
  build/fixtures/apks/glue-background-test.apk fixtures/expected/glue-background-test.logcat 1290x2796@3,en-US
