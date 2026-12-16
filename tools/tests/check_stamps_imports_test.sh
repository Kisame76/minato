#!/bin/bash
# The analysis stamp (tools/write-check-stamps.sh) leaves out the targets that make no report. That holds only while no
# reporting target depends on one of them: no import of one in the reporting targets' sources, no dependency on one in
# Package.swift. Reads the real tree (importer/APKKit); a target in neither list is write-check-stamps.sh's own error.
set -euo pipefail
root="$(cd "$(dirname "$0")/../.." && pwd)"
cd "$root/importer/APKKit"
others="APKSession|APKBench|APKPack"
fail() { echo "FAIL: $*"; exit 1; }

reporting=(Sources/APKKit Sources/APKFormats Sources/APKLibrary Sources/APKSigning)
hits="$(grep -rnE "^[[:space:]]*(@testable )?(public )?import ($others)\b" "${reporting[@]}" || true)"
[[ -z "$hits" ]] || fail "a reporting target imports one that the stamp leaves out:
$hits"

/usr/bin/python3 -I - Package.swift "$others" <<'PY' || exit 1
import re, sys
text, others = open(sys.argv[1]).read(), set(sys.argv[2].split("|"))
for reporting in ("APKKit", "APKFormats", "APKLibrary", "APKSigning"):
    match = re.search(r'\.target\(name: "%s"(?:, dependencies: \[([^\]]*)\])?' % reporting, text)
    if match is None:
        print(f"FAIL: no .target(name: \"{reporting}\" in Package.swift"); sys.exit(1)
    wanted = set(re.findall(r'"(\w[\w-]*)"', match.group(1) or ""))
    if wanted & others:
        print(f"FAIL: {reporting} depends on {sorted(wanted & others)}"); sys.exit(1)
PY
echo "PASS: the reporting targets do not reach the targets the stamp leaves out"
