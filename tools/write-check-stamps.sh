#!/bin/bash
# Writes check-stamps.txt into the app bundle (ADR-0055 decision 5, amended 2026-12-14): one "<name> <SHA-256>" line
# for each group of sources below, so that a new Minato checks the library again only when the code that decides a
# report changed ("analysis"), and converts and signs an app's libraries again at its next tap only when the code that
# makes containers changed ("conversion"). The library adds the digests of the guest's two lists to the analysis
# stamp itself. A source that decides either and is missing here keeps old reports or containers: name its folder.
#
#   write-check-stamps.sh            from an Xcode build phase: SRCROOT, TARGET_BUILD_DIR and
#                                    UNLOCALIZED_RESOURCES_FOLDER_PATH name the tree and the bundle
#   write-check-stamps.sh <out>      writes <out> for the tree SRCROOT (default: the current folder)
set -euo pipefail

here="$(cd "$(dirname "$0")" && pwd)"
cd "${SRCROOT:-.}"
out="${1:-$TARGET_BUILD_DIR/$UNLOCALIZED_RESOURCES_FOLDER_PATH/check-stamps.txt}"

# The converter, the container format it writes, the packed relocations it checks and the app's wrapper around it.
conversion=(importer/converter/CMakeLists.txt importer/converter/capi importer/converter/include
  importer/converter/src runtime/include/APKRuntime/apkrt.h runtime/include/APKRuntime/container_format.h
  runtime/include/APKRuntime/packed_relocations.h app/Sources/Signing/CodeSigning.swift)
# The analyzer, the import's checks and the app's setup of them, and the converter's own check: the Swift targets that
# make a report (APKKit <- APKFormats <- APKLibrary, with APKSigning) and, of the app, the setup and the signing.
reporting=(APKKit APKFormats APKLibrary APKSigning)
# The targets that make no report: APKSession and what only the app's session reads, the benchmark, the APK packer
# and the command-line tools. tools/tests/check_stamps_imports_test.sh checks that no reporting target imports them.
others=(APKSession APKBench APKPack apk-inspect bench-plan make-apk)
# A target in neither list is a hole in the stamp, whichever way it should count: name it in one of them.
for target in importer/APKKit/Sources/*/; do
  name="$(basename "$target")"
  case " ${reporting[*]} ${others[*]} " in
    *" $name "*) ;;
    *) echo "write-check-stamps: importer/APKKit/Sources/$name is in neither list (reporting or others)" >&2; exit 1 ;;
  esac
done
analysis=(importer/APKKit/Package.swift app/Sources/Signing app/Sources/Library/LibraryModel.swift "${conversion[@]}")
for name in "${reporting[@]}"; do analysis+=("importer/APKKit/Sources/$name"); done

stamp() { python3 "$here/prepared-stamp.py" compute "$@"; }
mkdir -p "$(dirname "$out")"
printf 'analysis %s\nconversion %s\n' "$(stamp "${analysis[@]}")" "$(stamp "${conversion[@]}")" > "$out.tmp"
mv "$out.tmp" "$out"
