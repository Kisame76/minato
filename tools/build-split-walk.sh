#!/bin/bash
# Builds split-walk-test as a split set, as Play serves an app whose native libraries the device extracts: bundletool
# puts its JNI library, compressed (the bundle's uncompressNativeLibraries is off, so the manifest's extractNativeLibs
# true stays), in the ABI config split, and its strings and drawable in language and density config splits. The
# module holds tools/build-java-test-app.sh's classes.dex and library of the app and the app's resources. The set is
# signed with tools/make-apk.sh's key.
# Writes build/split-walk/split-walk.apks, which tools/android-reference.sh installs as the device's splits
# (APK_SET=build/split-walk/split-walk.apks tools/android-reference.sh --app split-walk-test), and in
# build/split-walk/set every APK of the set an Android 15 device of any density with English and German may get, named
# as an install names them: base.apk and split_config.<config>.apk (tools/split-walk-check.sh).
# Usage: tools/build-split-walk.sh [--key <folder>]
set -euo pipefail
cd "$(dirname "$0")/.."

die() {
  echo "build-split-walk: $1" >&2
  exit 1
}
key=$HOME/.android/minato-debug-key
if [[ $# -ge 2 && "$1" == --key ]]; then
  key=$2
  shift 2
fi
[[ $# -eq 0 ]] || die "usage: tools/build-split-walk.sh [--key <folder>]"
APP=fixtures/apps/split-walk-test
BUILT=build/split-walk-test
LIBRARY=$BUILT/lib/libsplit-walk-test.so
DEX=$BUILT/dex/classes.dex
JAR=$(/usr/bin/python3 tools/fetch-bundletool.py 2>/dev/null) \
  || die "bundletool differs from its pin or is missing (tools/fetch-bundletool.py)"
JDK=$(echo build/tools/jdk-17/*/Contents/Home)
AAPT2=build/aapt2/aapt2
FRAMEWORK_RES=build/framework-res/framework-res.apk
[[ -x "$JDK/bin/java" ]] || die "no JDK: run tools/fetch-sources.py --set art first"
[[ -x "$AAPT2" ]] || die "no $AAPT2 (tools/build-aapt2.sh)"
[[ -f "$FRAMEWORK_RES" ]] || die "no $FRAMEWORK_RES (tools/build-framework-res.sh)"
[[ -f "$LIBRARY" && -f "$DEX" ]] || die "no $LIBRARY or $DEX (tools/build-java-test-app.sh split-walk-test)"
[[ -f "$key/key.der" && -f "$key/certificate.der" ]] \
  || die "no key.der and certificate.der in $key: tools/make-apk.sh makes them on first use"

OUT=build/split-walk
work=""
cleanup() {
  [[ -z "$work" || -n "${KEEP_WORK:-}" ]] || rm -rf "${work:?}"
}
trap cleanup EXIT
work=$(mktemp -d "${TMPDIR:-/tmp}/build-split-walk.XXXXXX")
chmod 700 "$work"

"$AAPT2" compile --dir "$APP/res" -o "$work/compiled.zip"
"$AAPT2" link --proto-format -o "$work/linked.apk" -I "$FRAMEWORK_RES" --manifest "$APP/AndroidManifest.xml" \
  "$work/compiled.zip"
/usr/bin/python3 - "$work/linked.apk" "$DEX" "$LIBRARY" "$work/base.zip" <<'PY'
import os
import sys
import zipfile

linked, dex, library, module = sys.argv[1:]
with zipfile.ZipFile(linked) as apk, zipfile.ZipFile(module, "w", zipfile.ZIP_DEFLATED) as out:
    for entry in apk.infolist():
        name = "manifest/AndroidManifest.xml" if entry.filename == "AndroidManifest.xml" else entry.filename
        out.writestr(name, apk.read(entry))
    out.write(dex, "dex/classes.dex")
    out.write(library, "lib/arm64-v8a/" + os.path.basename(library))
PY
echo '{"optimizations": {"uncompressNativeLibraries": {"enabled": false}}}' >"$work/config.json"
"$JDK/bin/java" -jar "$JAR" build-bundle --modules="$work/base.zip" --config="$work/config.json" \
  --output="$work/split-walk.aab" >/dev/null

# The keystore: make-apk's key and certificate as PEM, then a PKCS#12 under a random password, all in the private
# folder, as tools/build-activity-splits.sh makes it.
(
  umask 077
  head -c 32 /dev/urandom | base64 | tr -d '\n' >"$work/password" \
    && /usr/bin/openssl rsa -inform DER -in "$key/key.der" -out "$work/key.pem" 2>/dev/null \
    && /usr/bin/openssl x509 -inform DER -in "$key/certificate.der" -out "$work/certificate.pem" \
    && /usr/bin/openssl pkcs12 -export -inkey "$work/key.pem" -in "$work/certificate.pem" -name minato \
      -passout "file:$work/password" -out "$work/key.p12"
) || die "the key in $key cannot be made into a keystore"
"$JDK/bin/java" -jar "$JAR" build-apks --bundle="$work/split-walk.aab" --output="$work/split-walk.apks" \
  --aapt2="$AAPT2" --ks="$work/key.p12" --ks-key-alias=minato --ks-pass="file:$work/password" \
  --key-pass="file:$work/password" >"$work/build-apks.log" 2>&1 \
  || { sed 's/^/  /' "$work/build-apks.log" >&2; die "bundletool cannot build the set"; }

rm -rf "${OUT:?}"
mkdir -p "$OUT/set"
# Every split a device may get: one extraction per density bucket bundletool targets, each for English and German.
for density in 120 160 213 240 320 480 640; do
  cat >"$work/device.json" <<JSON
{"supportedAbis": ["arm64-v8a"], "supportedLocales": ["en", "de"], "screenDensity": $density, "sdkVersion": 35}
JSON
  rm -rf "$work/chosen"
  "$JDK/bin/java" -jar "$JAR" extract-apks --apks="$work/split-walk.apks" --output-dir="$work/chosen" \
    --device-spec="$work/device.json" >/dev/null
  /usr/bin/python3 - "$work/chosen" "$OUT/set" <<'PY'
import filecmp
import os
import re
import shutil
import sys

source, target = sys.argv[1:]
for entry in sorted(os.listdir(source)):
    if not entry.endswith(".apk"):
        continue
    module, _, config = re.sub(r"_\d+$", "", entry[:-4]).partition("-")
    if module != "base":
        sys.exit(f"build-split-walk: a split of another module: {entry}")
    name = "base.apk" if config == "master" else f"split_config.{config}.apk"
    path = os.path.join(target, name)
    if os.path.exists(path):
        if not filecmp.cmp(os.path.join(source, entry), path, shallow=False):
            sys.exit(f"build-split-walk: two extractions give different {name}")
        continue
    shutil.copyfile(os.path.join(source, entry), path)
PY
done
# The set as the fixture needs it: the library only in the ABI split, compressed and byte for byte the built one.
/usr/bin/python3 - "$OUT/set" "$LIBRARY" <<'PY' || die "the set does not hold the library as the fixture needs it"
import os
import sys
import zipfile

folder, library = sys.argv[1:]
name = "lib/arm64-v8a/" + os.path.basename(library)
with zipfile.ZipFile(os.path.join(folder, "base.apk")) as base:
    if any(entry.startswith("lib/") for entry in base.namelist()):
        sys.exit("  the base holds a library")
with zipfile.ZipFile(os.path.join(folder, "split_config.arm64_v8a.apk")) as split:
    entry = split.getinfo(name)
    if entry.compress_type != zipfile.ZIP_DEFLATED:
        sys.exit(f"  {name} is stored, not compressed")
    if split.read(name) != open(library, "rb").read():
        sys.exit(f"  {name} differs from {library}")
PY
mv "$work/split-walk.apks" "$OUT/split-walk.apks"
echo "build-split-walk: wrote $OUT/split-walk.apks and $(ls "$OUT/set" | wc -l | tr -d ' ') APKs in $OUT/set:" \
  "$(cd "$OUT/set" && ls | tr '\n' ' ')"
