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

# The converter, the container format it writes and the app's wrapper around it.
conversion=(importer/converter/CMakeLists.txt importer/converter/capi importer/converter/include
  importer/converter/src runtime/include/APKRuntime/apkrt.h runtime/include/APKRuntime/container_format.h
  app/Sources/Signing/CodeSigning.swift)
# The analyzer, the import's checks and the app's setup of them, and the converter's own check.
analysis=(importer/APKKit/Package.swift importer/APKKit/Sources app/Sources/Signing
  app/Sources/Library/LibraryModel.swift "${conversion[@]}")

stamp() { python3 "$here/prepared-stamp.py" compute "$@"; }
mkdir -p "$(dirname "$out")"
printf 'analysis %s\nconversion %s\n' "$(stamp "${analysis[@]}")" "$(stamp "${conversion[@]}")" > "$out.tmp"
mv "$out.tmp" "$out"
