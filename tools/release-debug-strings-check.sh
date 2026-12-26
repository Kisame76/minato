#!/usr/bin/env bash
# Checks that a Release build of Minato carries none of the Debug-only check paths: the session check (SessionCheck and
# its tmp/session-check folder), its requests at launch (MINATO_CHECK_REQUESTS) and as minato://check URLs
# (CheckRequests), its console (MINATO_CHECK_CONSOLE, CheckConsole's line prefixes) and the Debug guest environment
# (tmp/guest-environment, DebugGuestEnvironment), the Debug line of Get Info over the converter's counts
# (DebugNativeCounts), the checks' park of a full ANGLE FIFO in the background (MINATO_BACKGROUND_PARK) and the checks'
# WebView switches (MINATO_WEBVIEW_HTTPS, MINATO_WEBVIEW_TRACE). It reads the app's executable and every framework
# binary in it with strings and nm.
# Test-only switches that no app build may carry, Debug or Release (ANGLE's MINATO_ANGLE_DROP_DISCARDS, which only the
# Mac's graphics tests use, and the framework's Mac-harness switches MINATO_GAPSCAN and MINATO_TEST_GRANTS, which only a
# Debug build's guest environment file or the Mac harness sets), must be in neither.
# The benchmark build's launch arguments that change what an APK run does (-benchmarkJavaPath, which starts it on the
# Java path, and -benchmarkGuestEnvironment, which adds to its guest environment) must not be in it either: their code
# is compiled only with APK_EMBED_BENCHMARK=YES (BENCHMARK).
# With a Debug build as a second argument it checks the other direction too: each marker must be in the
# Debug build, so a marker that no build carries (renamed code, or a short literal the compiler keeps inside the
# instructions) shows up instead of passing unseen. A benchmark build (tools/benchmark.sh's) as a third argument does
# the same for the benchmark markers.
# Usage: tools/release-debug-strings-check.sh <Release Minato.app> [<Debug Minato.app> [<benchmark Minato.app>]]
set -uo pipefail

# Literals of 16 bytes and more (Swift keeps shorter ones inside the code, where strings cannot see them) and the type
# names of the Debug-only code, as nm and the Swift metadata spell them.
MARKERS=(MINATO_CHECK_REQUESTS MINATO_CHECK_CONSOLE "minato-check-event " "minato-guest-log " "minato-guest-out "
  guest-environment SessionCheck CheckRequests CheckConsole CheckEventPrivacy DebugGuestEnvironment DebugNativeCounts
  MINATO_BACKGROUND_PARK MINATO_WEBVIEW_HTTPS MINATO_WEBVIEW_TRACE
  # Compile-time-locked switches: each is gated out of a Release build (#ifndef NDEBUG at its read), so its string
  # must be absent there too. MINATO_FAKE_NETWORK (session.cpp, the Mac fake path monitor) and MINATO_SCUDO_REGIONS
  # (dl.cpp, the scudo-region choice forced for the checks).
  MINATO_FAKE_NETWORK
  MINATO_SCUDO_REGIONS
  # The permission alert's check events of iOS's own prompt (PermissionPresenter, Debug only); the request
  # permission-deny itself is shorter than 16 bytes.
  "permission ios asked " "permission ios answered ")
# Literals of the Mac's tests only, in no app build. The framework reads MINATO_GAPSCAN and MINATO_TEST_GRANTS from the
# guest's environment in every build (framework.jar is one build), so no app binary may name them: a Release host then
# has no way to set them (its guest environment is the bars and MINATO_START_INTENT, GameSession). MINATO_GAPSCAN is
# shorter than 16 bytes, which Swift keeps inside the code: tools/test-grants-check.sh pins both names in the sources.
TEST_ONLY_MARKERS=(MINATO_ANGLE_DROP_DISCARDS MINATO_GAPSCAN MINATO_TEST_GRANTS)
# Literals of the benchmark build only (app/Benchmark/BenchmarkMode.swift, under #if BENCHMARK).
BENCHMARK_MARKERS=(-benchmarkJavaPath -benchmarkGuestEnvironment)

# Every Mach-O file of app $1: its executable and the frameworks' and dylibs' binaries.
binaries() {
  find "$1" -type f \( -perm -u+x -o -name '*.dylib' \) -print0 2>/dev/null |
    while IFS= read -r -d '' file; do
      file -b "$file" | grep -q 'Mach-O' && printf '%s\n' "$file"
    done
}

# The markers found in app $1 (MARKERS, or TEST_ONLY_MARKERS with a second argument test-only, BENCHMARK_MARKERS with
# benchmark), one "<marker> <file in the app>" per hit.
hits() {
  local app=$1 file text marker markers=("${MARKERS[@]}")
  case ${2:-} in
    test-only) markers=("${TEST_ONLY_MARKERS[@]}") ;;
    benchmark) markers=("${BENCHMARK_MARKERS[@]}") ;;
  esac
  while IFS= read -r file; do
    text=$( { strings -a "$file"; nm -U "$file" 2>/dev/null; } )
    for marker in "${markers[@]}"; do
      if grep -q -F -- "$marker" <<< "$text"; then printf '%s\t%s\n' "$marker" "${file#"$app"/}"; fi
    done
  done < <(binaries "$app")
}

[[ $# -ge 1 && -d "$1" ]] ||
  { echo "usage: $0 <Release Minato.app> [<Debug Minato.app> [<benchmark Minato.app>]]" >&2; exit 2; }
failed=0
release=$(hits "$1")
if [[ -n "$release" ]]; then
  echo "FAIL  Debug-only code in the Release build:"
  sed 's/^/      /' <<< "$release"
  failed=1
else
  echo "ok    the Release build carries none of the ${#MARKERS[@]} Debug-only markers ($(binaries "$1" | wc -l |
    tr -d ' ') binaries read)"
fi
release=$(hits "$1" benchmark)
if [[ -n "$release" ]]; then
  echo "FAIL  benchmark-only code in the Release build:"
  sed 's/^/      /' <<< "$release"
  failed=1
else
  echo "ok    the Release build carries none of the ${#BENCHMARK_MARKERS[@]} benchmark-only markers"
fi
if [[ $# -ge 2 ]]; then
  [[ -d "$2" ]] || { echo "no Debug app at $2" >&2; exit 2; }
  debug=$(hits "$2" | cut -f 1 | sort -u)
  missing=0
  for marker in "${MARKERS[@]}"; do
    grep -q -x -F -- "$marker" <<< "$debug" && continue
    echo "FAIL  the Debug build lacks the marker \"$marker\": the check would not see it in a Release build either"
    missing=1
  done
  [[ $missing == 1 ]] && failed=1 || echo "ok    the Debug build carries all ${#MARKERS[@]} markers"
fi
if [[ $# -ge 3 ]]; then
  [[ -d "$3" ]] || { echo "no benchmark app at $3" >&2; exit 2; }
  benchmark=$(hits "$3" benchmark | cut -f 1 | sort -u)
  missing=0
  for marker in "${BENCHMARK_MARKERS[@]}"; do
    grep -q -x -F -- "$marker" <<< "$benchmark" && continue
    echo "FAIL  the benchmark build lacks the marker \"$marker\": the check would not see it in a Release build either"
    missing=1
  done
  [[ $missing == 1 ]] && failed=1 ||
    echo "ok    the benchmark build carries all ${#BENCHMARK_MARKERS[@]} benchmark markers"
fi
for app in "$@"; do
  test_only=$(hits "$app" test-only)
  if [[ -n "$test_only" ]]; then
    echo "FAIL  a test-only switch in $app:"
    sed 's/^/      /' <<< "$test_only"
    failed=1
  else
    echo "ok    none of the ${#TEST_ONLY_MARKERS[@]} test-only markers in $app"
  fi
done
exit $failed
