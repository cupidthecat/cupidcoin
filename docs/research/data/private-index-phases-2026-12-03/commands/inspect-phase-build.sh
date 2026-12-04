#!/usr/bin/env bash
set -euo pipefail
kind=${1:?build kind required}
source_dir=/mnt/c/Users/imike/cupidcoin/build/private-index-phases
revision=79ae68aba52f55627a6b0408ea1fb8f3ff667e2b
case "$kind" in
  development)
    build_dir=/home/imike/.local/state/cupidcoin-validation/private-index-phases-development/gcc
    evidence_dir="$source_dir/build/development/identity-review-03"
    test ! -e "$evidence_dir"
    mkdir "$evidence_dir"
    ;;
  gcc|clang)
    build_dir="/home/imike/.local/state/cupidcoin-validation/private-index-phases-${revision:0:12}/$kind"
    evidence_dir="$source_dir/build/qualification/$revision/$kind"
    test "$(cat "$evidence_dir/exit-code.txt")" = 0
    ;;
  *) exit 2 ;;
esac
test ! -e "$evidence_dir/identity-command-output.log"
test ! -e "$evidence_dir/build-identity.json"
exec > >(tee "$evidence_dir/identity-command-output.log") 2>&1
trap 'result=$?; printf "%s\n" "$result" > "$evidence_dir/identity-exit-code.txt"' EXIT
set -x
date -u '+%Y-%m-%dT%H:%M:%SZ'
sha256sum "$source_dir/build/check-phase-build-identity.py" "$source_dir/build/check-phase-build-identity-selftest.py" \
  > "$evidence_dir/identity-helper-sha256.txt"
python3 -B "$source_dir/build/check-phase-build-identity-selftest.py"
python3 -B "$source_dir/build/check-phase-build-identity.py" --build-dir "$build_dir" \
  --output "$evidence_dir/build-identity.json"
sha256sum -c "$evidence_dir/identity-helper-sha256.txt"
date -u '+%Y-%m-%dT%H:%M:%SZ'
