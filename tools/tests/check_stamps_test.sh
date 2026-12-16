#!/bin/bash
# tools/write-check-stamps.sh on a made tree: the same tree gives the same stamps; a change in the analyzer moves only
# "analysis", a change in the converter moves both, and a converter test moves neither.
set -euo pipefail
tool="$(cd "$(dirname "$0")/.." && pwd)/write-check-stamps.sh"
tree="$(mktemp -d "${TMPDIR:-/tmp}/check-stamps.XXXXXX")"
trap 'rm -rf "${tree:?}"' EXIT
cd "$tree"
mkdir -p importer/APKKit/Sources/{APKKit,APKLibrary,APKSession,APKBench,APKPack} \
  importer/converter/{capi,include,src,tests} runtime/include/APKRuntime \
  app/Sources/Signing app/Sources/Library
for f in importer/APKKit/Package.swift importer/APKKit/Sources/APKKit/Analyzer.swift importer/converter/CMakeLists.txt \
  importer/APKKit/Sources/APKLibrary/Library.swift importer/APKKit/Sources/APKSession/LaunchDecision.swift \
  importer/APKKit/Sources/APKBench/Plan.swift importer/APKKit/Sources/APKPack/APKSigner.swift \
  importer/converter/capi/c_api.cpp importer/converter/include/elf.h importer/converter/src/convert.cpp \
  importer/converter/tests/convert_test.cpp runtime/include/APKRuntime/apkrt.h \
  runtime/include/APKRuntime/container_format.h app/Sources/Signing/CodeSigning.swift \
  app/Sources/Library/LibraryModel.swift; do
  echo "$f" > "$f"
done
stamps() { SRCROOT="$tree" "$tool" "$tree/out.txt"; cat "$tree/out.txt"; }
field() { awk -v name="$1" '$1 == name { print $2 }' <<< "$2"; }
fail() { echo "FAIL: $*"; exit 1; }

first="$(stamps)"
[[ "$(field analysis "$first")" =~ ^[0-9a-f]{64}$ && "$(field conversion "$first")" =~ ^[0-9a-f]{64}$ ]] \
  || fail "no two digests: $first"
[[ "$(stamps)" == "$first" ]] || fail "the same tree gave other stamps"

echo changed >> importer/converter/tests/convert_test.cpp
[[ "$(stamps)" == "$first" ]] || fail "a converter test moved a stamp"

# The targets that no report depends on (APKSession, APKBench, APKPack) move no stamp; the library's own code does.
for f in APKSession/LaunchDecision.swift APKBench/Plan.swift APKPack/APKSigner.swift; do
  echo changed >> "importer/APKKit/Sources/$f"
  [[ "$(stamps)" == "$first" ]] || fail "a change in $f moved a stamp"
done
echo changed >> importer/APKKit/Sources/APKLibrary/Library.swift
[[ "$(field analysis "$(stamps)")" != "$(field analysis "$first")" ]] || fail "a library change kept analysis"
echo "$first" >/dev/null
echo changed >> importer/APKKit/Sources/APKKit/Analyzer.swift
second="$(stamps)"
[[ "$(field analysis "$second")" != "$(field analysis "$first")" ]] || fail "an analyzer change kept analysis"
[[ "$(field conversion "$second")" == "$(field conversion "$first")" ]] || fail "an analyzer change moved conversion"

echo changed >> runtime/include/APKRuntime/container_format.h
third="$(stamps)"
[[ "$(field analysis "$third")" != "$(field analysis "$second")" ]] || fail "a format change kept analysis"
[[ "$(field conversion "$third")" != "$(field conversion "$second")" ]] || fail "a format change kept conversion"
# A target that is in neither list stops the script, so that no new target is a silent hole in the stamp.
mkdir importer/APKKit/Sources/APKNew && echo x > importer/APKKit/Sources/APKNew/New.swift
if SRCROOT="$tree" "$tool" "$tree/out2.txt" 2> "$tree/err.txt"; then fail "a new target was accepted"; fi
grep -q APKNew "$tree/err.txt" || fail "the error did not name the new target: $(cat "$tree/err.txt")"
echo "PASS: check stamps"
