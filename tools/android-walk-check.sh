#!/usr/bin/env bash
# Runs the android walk test on the Mac (framework/tests/java_app_run.py): builds apk-run and apk-convert for macOS into
# build/native/macos-app, and app_process with libandroid_runtime.so (incremental), framework.jar (about 10 s) and the
# app (seconds) every time, so it never tests an old binary; then starts android-walk-test through app_process and
# compares its log with Android 15's, fixtures/expected/android-walk-test.logcat (tools/android-reference.sh --app
# android-walk-test): which of the NDK's stable and the runtime's core libraries the module list holds and from which
# folder, which of a fixed list of system properties are set (and the value of those that are the same on every arm64
# Android 15 device), the environment's names and init's folder variables, and which auxiliary vector types getauxval
# knows with each one's class or fixed value. The lines of android-walk-test-device (the module and property counts,
# the counts per class and prefix, the lists of AOSP names, the class path variables' entries, the page size and the
# hardware capabilities' bit counts) are shown beside Android's in
# build/android-reference/android-walk-test-device.logcat.
# Needs tools/build-art.sh, tools/build-bionic.sh, tools/build-hwui.sh and tools/build-framework-res.sh first.
# Usage: tools/android-walk-check.sh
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

app=android-walk-test
package=io.github.kisame76.minato.test.androidwalk
# Known gaps: a line of the app's that starts with one of these texts (after "android-walk-test: ") is left out of
# both logs (java_app_run.py --gap) until the runtime gives what Android 15 gives; the app still logs it. Each group
# names its class and why: a runtime gap (the runtime does not give it yet), emulator only (the reference emulator
# differs from a device, and the runtime gives what a device gives), or the runtime needs it (the runtime's own value
# that its parts read).
known_gap=(
  # Runtime gap: libraries that Android 15's app process holds and the runtime's does not (the platform's own, as
  # libbinder, libgui and libmedia, which the zygote loads) or holds from another folder (ICU and libbase from ART's
  # rather than the i18n and system folders), and libneuralnetworks, which the runtime's process holds and Android's
  # does not.
  "module libc++.so:" "module libicu.so:" "module libneuralnetworks.so:" "module libandroidfw.so:" "module libbase.so:"
  "module libutils.so:" "module libbinder.so:" "module libui.so:" "module libgui.so:" "module libgraphicsenv.so:"
  "module libvndksupport.so:" "module libssl.so:" "module libcrypto.so:" "module libicuuc.so:" "module libicui18n.so:"
  "module libmedia.so:" "module libaudioclient.so:" "module libcamera_client.so:" "module libdebuggerd_client.so:"
  # Runtime gap: the zygote's sockets (ANDROID_SOCKET_*), which no app of the runtime has; the runtime needs its
  # SDL_DYNAMIC_API.
  "env names:"
  # Runtime gap: the auxiliary vector of Android's app process, which the zygote forks: IDs other than the app's and
  # AT_SECURE set; and AT_MINSIGSTKSZ, which Linux 6.6 gives and the runtime does not yet.
  "auxv types:" "auxv AT_UID:" "auxv AT_EUID:" "auxv AT_GID:" "auxv AT_EGID:" "auxv AT_SECURE:" "auxv AT_MINSIGSTKSZ:"
  # Emulator only: the emulator sets qemu.sf.lcd_density in its place; a device sets ro.sf.lcd_density, which every
  # app may read and DisplayMetrics reads.
  "prop ro.sf.lcd_density:"
  # The runtime needs it: libvulkan loads vulkan.<name>.so by it, so it names MoltenVK's driver, and only while the
  # host provides Vulkan, which this check's run does not.
  "prop ro.hardware.vulkan:"
)
gaps=()
for line in ${known_gap[@]+"${known_gap[@]}"}; do gaps+=(--gap "$line"); done
tools/build-java-test-app.sh "$app" >/dev/null
python3 framework/tests/java_app_run.py ${gaps[@]+"${gaps[@]}"} "$app" "$package" "$package.AndroidWalkApplication" \
  build/art build/bionic/lib build/bionic/system build/hwui/lib build/sources/icu/icu4c/source/stubdata/icudt75l.dat \
  "$NATIVE/importer/converter/apk-convert" "$NATIVE/runtime/apk-run" "build/$app-check" \
  build/framework-native/app_process64 build/framework/framework.jar build/framework-res/framework-res \
  "build/$app/$app.apk" "fixtures/expected/$app.logcat"
