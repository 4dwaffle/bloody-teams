#!/usr/bin/env bash
# Measures a start of the whole app with an account of a real size on a scripted Teams, and prints a Markdown table (`docs/performance.md`).
# Nothing leaves this computer, and no folder of the user is touched. In Git Bash, or a shell of macOS or Linux:
#
#   tools/bench.sh [--pace 0,150,400,slow] [--runs 3] [--requests] [--targets]
#
# Compare only tables that one computer made with the same load. BENCH_EXE=<path> measures a program that is built already.
set -euo pipefail
cd "$(dirname "$0")/.."
native() { if command -v cygpath > /dev/null; then cygpath -w "$1"; else echo "$1"; fi; }
temp="${BLOOD_TEMP:-${TEMP:-${TMPDIR:-/tmp}}}"; command -v cygpath > /dev/null && temp="$(cygpath -u "$temp")"
root="${BENCH_TEMP:-${temp%/}/bench-$$}"
mkdir -p "$root/home"
trap 'rm -rf "$root/home"; [ -n "${BENCH_EXE:-}" ] || rm -f "$root/bench.exe"; rmdir "$root" 2>/dev/null || true' EXIT
exe="${BENCH_EXE:-$root/bench.exe}"
[ -n "${BENCH_EXE:-}" ] || tools/blood-slot.sh build teams.bench.main -o "$exe"
BLOODY_TEAMS_HOME="$(native "$root/home")" "$exe" "$@"
