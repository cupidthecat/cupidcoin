#!/usr/bin/env bash
set -euo pipefail
revision=${1:?benchmark revision required}
[[ "$revision" =~ ^[0-9a-f]{40}$ ]]
source_dir=/mnt/c/Users/imike/cupidcoin/build/private-index-reclamation
validation_root=/home/imike/.local/state/cupidcoin-validation/private-index-benchmark-${revision:0:12}
benchmark="$validation_root/gcc/private_index_collection_bench"
evidence_dir="$source_dir/build/measurements/$revision"
test -x "$benchmark"
test ! -e "$evidence_dir"
mkdir -p "$evidence_dir/fixtures" "$evidence_dir/runs"
exec > >(tee "$evidence_dir/command-output.log") 2>&1
capture() {
  local label=$1
  shift
  local result=0
  "$@" > "$evidence_dir/runs/$label.jsonl" 2> "$evidence_dir/runs/$label.stderr.txt" || result=$?
  printf '%s\n' "$result" > "$evidence_dir/runs/$label.exit.txt"
  test "$result" -eq 0
  test ! -s "$evidence_dir/runs/$label.stderr.txt"
}
set -x
date -u '+%Y-%m-%dT%H:%M:%SZ'
sha256sum "$benchmark" > "$evidence_dir/binary-sha256.txt"
capture vfs-self-check "$benchmark" vfs-self-check
for blocks in 256 1024; do
  capture "$blocks-record" "$benchmark" record "$evidence_dir/fixtures/$blocks.bin" "$blocks"
  capture "$blocks-off" "$benchmark" replay "$evidence_dir/fixtures/$blocks.bin" off 64
  capture "$blocks-collect" "$benchmark" replay "$evidence_dir/fixtures/$blocks.bin" collect 64
done
(
  cd "$evidence_dir"
  sha256sum fixtures/256.bin fixtures/1024.bin
) > "$evidence_dir/fixtures.sha256"
printf '%s\n' "$revision" > "$evidence_dir/revision.txt"
date -u '+%Y-%m-%dT%H:%M:%SZ'
printf '0\n' > "$evidence_dir/exit-code.txt"
