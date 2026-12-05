# Testnet package switch and rollback rehearsal

On December 4, 2026, an x86-64 WSL 2 workstation synchronized a fresh
schema-v2 `testnet-v1` node over public IPv4. It downloaded 14 blocks in
one bounded pass, using 12,526 bytes of protocol budget. A separate process
verified the stored chain and reported height 14, 15 UTXOs, an empty mempool
and no recovered tail.

The public seed was running [Linux preview 2](https://github.com/cupidthecat/cupidcoin/releases/tag/testnet-v1-linux-preview.2),
revision `901127c416ee22abb315bbe182f0ba4dbe08dff9`. The running executable
and the executable in that release both had SHA-256
`1523a7bec18b3e3e029727482bc29a36b998ebd96b3046a719235b3099ebc18b`.
GitHub returned no build attestation for the old archive. The installed
executable digest supplied the reference for the rollback binary.

## Package and state checks

The first candidate was `d57215967a6c24c36e4a4ab9518c9b64ff4872a4`.
Its [Core run](https://github.com/cupidthecat/cupidcoin/actions/runs/47354704109)
passed GCC, Clang sanitizers and GCC ARM64. Both native packages and the
attestation job passed in the [package run](https://github.com/cupidthecat/cupidcoin/actions/runs/47355081011).
The downloaded x86-64 archive matched the workflow checksum
`d457918040630da3b5dffc837aecb16ee3bd1e2e194c0ebfaa7b93870abd91f1`.
GitHub attestation verification matched the archive digest, signer workflow,
main branch, full revision and hosted runner requirement. The local package
verifier reproduced the hosted binary digests, genesis IDs and ELF runtime
inventory. Its regtest archive export, rejection of a wrong commitment and
full verification after restoration passed.

Two copies of the stopped testnet directory verified under the old and new
packages. Both kept SQLite schema version 2. The rehearsal switched the
package path and verified the original disposable directory with the new
binary. The candidate exported the testnet history, replayed it in resident
and disk-selected modes, and restored it to a new directory. Both replays
reported the same source commitment and cleaned up the disk scratch space.
The ordinary node independently verified the restoration. The rehearsal
then retained the candidate directory, copied the stopped backup into a new
directory and opened it with the old package.

The selected tip was identical in each comparison.

```text
00022698ad5379c692e265189b438731abefd73c380916be2b8be305a4b46aead1e9599c222f9808c6d5671ff396060e
```

The comparison included network, height, tip, cumulative work, UTXO count,
stored block count, mempool count and tail-recovery status. The archive
contained 14 records, 8,832 canonical body bytes and 9,840 bytes overall.

## Combined archive and network revision

The rehearsal was repeated at `b6e1806041a449a05b9a522025456fb00affb897`
after the package recovery checks and historical body request merged. GCC,
Clang sanitizers and GCC ARM64 passed on that exact commit. Both native
Linux packages passed their hosted tests and their downloaded archives
passed provenance verification against the same source commit.
[Core run](https://github.com/cupidthecat/cupidcoin/actions/runs/47358365776)
[Package run](https://github.com/cupidthecat/cupidcoin/actions/runs/47358423330)

| Package | Archive SHA-256 |
| --- | --- |
| Linux x86-64 | `5405bcf0a7b910a54f1c9b7d21a99519b8a99803a390d3dc68cfc99e18a70e92` |
| Linux ARM64 | `72e00eb3fc381d1e6ae7aa06d2a3f05b37be5d4f494d3748b978bcb949de6cc2` |

The x86-64 package also passed local regtest archive replay, independent
body checksum comparison and exact body recovery. The upgrade guide's
report check accepted both the hosted and local results. Three controls
failed as expected when the report lacked the cleanup field, marked body
recovery as failed, or came from the earlier qualification without disk
checks.

An unprivileged `run` process served local IPv4 and IPv6 loopback listeners
before the switch, with the candidate, and after rollback. At each stage
the running process's executable matched its package digest. A fresh peer
running the other version synchronized over each address family, for six
sync and full verification pairs. Each reached the same height-14 state.
Each listener process stopped cleanly before its directory was copied or
reopened. The schema-v2 clone comparisons, archive replay and rollback
also passed with the combined revision.

## Reproduce the disposable switch

Verify the archives using the [package guide](../deployment/testnet-v1-linux.md).
Set `OLD` and `NEW` to the absolute paths of the extracted packages, and
`PUBLIC_IPV4` to the seed's published IPv4 address. Run as an ordinary user
in Linux with Bash, Python 3 and jq. `ROOT` is a new directory on a Linux
filesystem.

```bash
set -euo pipefail
umask 077
: "${OLD:?set OLD to the extracted preview package}"
: "${NEW:?set NEW to the extracted candidate package}"
: "${PUBLIC_IPV4:?set PUBLIC_IPV4 to the seed address}"
ROOT=$(mktemp -d)
PROFILE=testnet-v1
node() {
  local package=$1 directory=$2
  shift 2
  "$package/bin/cupidcoin" --network "$PROFILE" --datadir "$directory" "$@"
}
identity() {
  jq -eS 'select(.network == "testnet-v1" and .recovered_tail == false) |
    {network,height,tip,chainwork,utxos,stored_blocks,mempool,recovered_tail}' "$1"
}
node "$OLD" "$ROOT/source" sync "$PUBLIC_IPV4:39454" \
  --max-blocks 32 --max-bytes 2097152 --max-time-ms 15000 > "$ROOT/sync.json"
jq -e '.stop == "complete" and .height > 0' "$ROOT/sync.json" >/dev/null
node "$OLD" "$ROOT/source" verify > "$ROOT/reference.json"
identity "$ROOT/reference.json" > "$ROOT/expected.json"
cp -a "$ROOT/source" "$ROOT/backup"
for label in old new; do cp -a "$ROOT/backup" "$ROOT/$label-check"; done
schema() {
  python3 - "$1" <<'PY'
import pathlib
import sqlite3
import sys

uri = (pathlib.Path(sys.argv[1]) / "chainstate.sqlite").as_uri() + "?mode=ro"
with sqlite3.connect(uri, uri=True) as db:
    print(db.execute("PRAGMA user_version").fetchone()[0])
PY
}
for label in source old-check new-check; do test "$(schema "$ROOT/$label")" = 2; done
node "$OLD" "$ROOT/old-check" verify > "$ROOT/old.json"
node "$NEW" "$ROOT/new-check" verify > "$ROOT/new.json"
for label in old-check new-check; do test "$(schema "$ROOT/$label")" = 2; done
for label in old new; do
  identity "$ROOT/$label.json" > "$ROOT/$label.identity"
  cmp "$ROOT/expected.json" "$ROOT/$label.identity"
done

mkdir "$ROOT/scratch"
HISTORY="$NEW/bin/cupidcoin-history"
ARCHIVE="$ROOT/testnet-history.bin"
node "$NEW" "$ROOT/source" verify > "$ROOT/switched.json"
test "$(schema "$ROOT/source")" = 2
"$HISTORY" export "$PROFILE" "$ROOT/source" "$ARCHIVE" > "$ROOT/export.json"
COMMITMENT=$(jq -er .commitment "$ROOT/export.json")
"$HISTORY" verify "$PROFILE" "$ARCHIVE" "$COMMITMENT" > "$ROOT/resident.json"
"$HISTORY" verify-disk "$PROFILE" "$ARCHIVE" "$ROOT/scratch" "$COMMITMENT" > "$ROOT/disk.json"
cmp "$ROOT/resident.json" "$ROOT/disk.json"
test -z "$(find "$ROOT/scratch" -mindepth 1 -maxdepth 1 -print -quit)"
"$HISTORY" restore "$PROFILE" "$ARCHIVE" "$ROOT/restored" "$COMMITMENT"
node "$NEW" "$ROOT/restored" verify > "$ROOT/restored.json"
mv "$ROOT/source" "$ROOT/candidate-state"
cp -a "$ROOT/backup" "$ROOT/source"
node "$OLD" "$ROOT/source" verify > "$ROOT/rollback.json"
test "$(schema "$ROOT/source")" = 2
for label in switched restored rollback; do
  identity "$ROOT/$label.json" > "$ROOT/$label.identity"
  cmp "$ROOT/expected.json" "$ROOT/$label.identity"
done
```

## Operational limits

The December 5 rehearsal ran the switch and rollback in disposable systemd
units on the seed host. [Systemd rehearsal](testnet-systemd-rehearsal-2026-12-05.md)

The public process kept the same PID, executable digest and zero reported
restarts across these checks. Both advertised listeners existed on the seed.
WSL had no IPv6 route to the seed and a direct Windows IPv6 TCP attempt
timed out. External IPv6, an actual systemd cutover on the seed and sustained
operation by independently administered nodes remain open in
[issue #7](https://github.com/cupidthecat/cupidcoin/issues/7).

## Whitepaper build

The paper describes the archive replay and block-body lookup in its
storage and transport sections. Two cached Tectonic 0.17.0 builds with
`SOURCE_DATE_EPOCH=1796342400` produced identical 52-page PDFs. SHA-256
of the checked-in PDF is
`58a93dd3b71094a5bde1f845f417461620bf1ae8f37666acbf0e1455a8bd464c`.
The first 20 Poppler renders matched the preceding paper. Pages 21 through
52 were inspected for layout and clipping, with full-page review of the
added sections on pages 22 and 28.
