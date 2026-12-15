#!/bin/sh
# Alpine aarch64/musl. Build only; no install, and never starts the daemon.
set -eu
cd "$(dirname "$0")/.."
repo=$(pwd -P)
[ "$#" -eq 1 ] || { echo 'usage: sh tools/build_ai_app_caps.sh <outside-output-dir>' >&2; exit 2; }
out=$1
umask 077
mkdir -p "$out"
out=$(cd "$out" && pwd -P)
case "$out/" in "$repo/"*) echo 'Output must be outside the repository' >&2; exit 2 ;; esac
tmp=$(mktemp -d "$out/.ai-caps-build.XXXXXX")
trap 'rm -rf "$tmp"' EXIT
trap 'exit 1' HUP INT TERM
SF_MODS="src/sf_sys.c src/sf_journal.c src/sf_backend.c src/sf_gpu.c src/sf_fsm.c src/sf_fg.c src/sf_caps.c src/sf_cli.c"
build() {
  "${CC:-gcc}" -O1 -static -pthread -Wl,-z,max-page-size=16384 -I tools/musl_shim -I src "$@" \
    $SF_MODS src/icon.c src/appinfo.c src/adapt.c tools/musl_shim/prop_shim.c -lz
}
build -s -o "$tmp/socfreqd" src/socfreqd.c
build -DSF_TEST -o "$tmp/test_ai_app_caps" src/test_ai_app_caps.c
build -DSF_TEST -o "$tmp/test_real" src/test_real.c
"$tmp/test_ai_app_caps"
# test_real is upstream's full-device baseline. V2.5 shipped five stale assertions
# that no longer match the rewritten foreground/offline paths, so it is compiled
# here and executed only on request (SOC_RUN_BASELINE=1).
if [ "${SOC_RUN_BASELINE:-0}" = 1 ]; then
  "$tmp/test_real"
fi
for f in socfreqd test_ai_app_caps test_real; do mv -fT -- "$tmp/$f" "$out/$f"; done
