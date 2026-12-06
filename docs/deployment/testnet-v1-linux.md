# Linux testnet-v1 node package

This package contains the CupidCoin node, the offline `cupidcoin-history`
utility, the source and build inventory, OpenSSL's license, and a systemd service for the valueless `testnet-v1`
profile. It uses the host's Linux loader and standard C and C++ runtime
libraries. `BUILD-INFO.json` records the source commit, compiler versions,
required ELF symbol versions and SHA-256 digests for each executable. Use an archive built for
your architecture and a compatible system runtime.

## Build and compare

On Linux x86-64 or ARM64, use a C and C++20 compiler, CMake, Python 3,
Git, binutils, Make, Perl, curl and tar. Run from the source commit to
package. Specify the same compiler and dependency archives for comparisons
between hosts.

```sh
CC=gcc CXX=g++ python3 contrib/check-node-rebuild.py \
  --rebuild-dependencies --package-dir build/packages --jobs 4
```

The command extracts the committed tree twice. Each build compiles its own
OpenSSL and SQLite libraries after checking the pinned source archives. It
compares the static libraries, both executables and package before publishing
the archive. Entries have fixed order, permissions, ownership and commit
timestamps. The gzip header carries the same timestamp and has an empty
filename field. The command prints the final archive's SHA-256. These checks
compare builds using matched inputs and toolchains. [Reproducible Builds archive metadata](https://reproducible-builds.org/docs/archives/)

## Hosted release candidates

The `Linux testnet packages` workflow builds native x86-64 and ARM64
candidates on Ubuntu 22.04. Each job compares two clean builds, checks the
archive inventory and both executable architectures and ELF runtimes. It runs the packaged node
against the pinned genesis of each test profile, then exports, verifies and restores
three disposable regtest blocks using the packaged archive utility. The ordinary
node fully verifies the restored chain. The workflow also checks disk replay
against the resident verifier, rejects a wrong commitment and checks scratch
cleanup. It locates the selected block and recovers it using the checksum of
canonical bytes exported independently by the packaged node. Qualification
records per-binary SHA-256 and runtime requirements, the archive commitment,
the restored tip and the recovery checks.
Download the architecture
artifact for its archive, `SHA256SUMS` and the qualification result.

The current verifier requires package layout 2, identified by
`package_layout: 2` in `BUILD-INFO.json`. Both executable paths must be present.
For an older node-only release, explicitly pass `--layout 1` to
`contrib/testnet_package.py` with that release's revision and source date epoch.
Layout 1 has no layout field and its ELF inventory describes only the node.
The verifier still checks its original exact member list, digests, runtime and
genesis identities; it cannot qualify history archive operations. Use the default
layout for new release candidates, never fall back to layout 1 because a binary is missing.
To require the new disk replay and recovery checks locally, pass
`--require-disk-history`. Older layout 2 packages that predate these commands
can still be checked without this flag; their reports omit the disk recovery results.

Run the workflow against the approved default-branch revision when preparing
a preview. The final job signs a GitHub build provenance attestation for both
archives. Pull request runs build and test packaging changes. The release
maintainer verifies the attestation and downloaded digest before attaching
the archive to a preview release.

Verify an official attested preview against the commit named by its release
tag before installing. Supply the full commit to `REVISION` and set `ARCHIVE`
to the downloaded tarball.

```sh
gh attestation verify "$ARCHIVE" --repo cupidthecat/cupidcoin \
  --signer-workflow cupidthecat/cupidcoin/.github/workflows/testnet-packages.yml \
  --source-ref refs/heads/main --source-digest "$REVISION" --deny-self-hosted-runners
```

The attestation authenticates the archive digest and its GitHub workflow
origin. The build inventory includes the runner's compiler and ELF runtime
requirements. Operators can independently rebuild the exact revision with a
matching toolchain. [GitHub artifact attestation verification](https://docs.github.com/en/actions/how-tos/secure-your-work/use-artifact-attestations/verify-attestations)

To verify both node packages and both Ubuntu wallet packages together,
download the successful default-branch workflow artifacts into separate
directories, preserving their artifact names. Set `NODE_RUN` and
`WALLET_RUN` to the workflow run IDs for the same `REVISION`:

```sh
gh run download "$NODE_RUN" --dir build/release-check/node
gh run download "$WALLET_RUN" --dir build/release-check/wallet
python3 contrib/verify-testnet-release.py --revision "$REVISION" \
  --node-dir build/release-check/node --wallet-dir build/release-check/wallet
```

Use a private download directory that other processes cannot modify during
verification. The command checks the manifests and verifies each package
against the exact commit, main branch and expected hosted signing workflow.
It emits a digest receipt only when all four checks succeed. It does not
install packages, authenticate the separate qualification JSON reports or
perform an independent rebuild or security audit.

## Install a seed node

Compare the archive SHA-256 against the digest from your trusted source or
rebuild the matching revision. Extract it into a new directory. Run the
commands below from the extracted package on a systemd Linux host. For an
existing installation, follow the reversible upgrade procedure below.

```sh
getent passwd cupidcoin-testnet >/dev/null || sudo useradd --system --user-group \
  --no-create-home --shell /usr/sbin/nologin cupidcoin-testnet
sudo install -d -m 0755 /opt/cupidcoin-testnet-v1/bin
sudo install -m 0755 bin/cupidcoin /opt/cupidcoin-testnet-v1/bin/cupidcoin
sudo install -m 0755 bin/cupidcoin-history /opt/cupidcoin-testnet-v1/bin/cupidcoin-history
sudo install -m 0644 BUILD-INFO.json /opt/cupidcoin-testnet-v1/BUILD-INFO.json
sudo install -m 0644 cupidcoin-testnet-v1.service /etc/systemd/system/
sudo systemd-analyze verify /etc/systemd/system/cupidcoin-testnet-v1.service
sudo systemctl daemon-reload
sudo systemctl enable --now cupidcoin-testnet-v1.service
```

The service runs under `cupidcoin-testnet` without elevated capabilities.
Systemd creates an owner-only `/var/lib/cupidcoin-testnet-v1` and leaves the
rest of the filesystem read-only from the service. The example uses
`127.0.0.1:39454` for local verification. It runs without a wallet or mining
worker. [systemd service execution settings](https://www.freedesktop.org/software/systemd/man/latest/systemd.exec.html)

To serve a public IPv4 endpoint, use `sudo systemctl edit cupidcoin-testnet-v1`
and replace `PUBLIC_IPV4` with your reachable address. Ensure the host and
provider allow inbound TCP to the chosen port. An operator running an
independent peer can use the same numeric endpoint to bootstrap.

```ini
[Service]
ExecStart=
ExecStart=/opt/cupidcoin-testnet-v1/bin/cupidcoin --network testnet-v1 --datadir /var/lib/cupidcoin-testnet-v1 run --listen 0.0.0.0:39454 --discover-port 39454 --advertise PUBLIC_IPV4:39454
```

After editing, restart the service and check its listener. An independent
node on another host can synchronize into an empty private directory.

```sh
bin/cupidcoin --network testnet-v1 --datadir "$HOME/testnet-v1-peer" sync PUBLIC_IPV4:39454
bin/cupidcoin --network testnet-v1 --datadir "$HOME/testnet-v1-peer" verify
```

## Upgrade an existing seed and retain a rollback point

Use a maintenance window approved by the operator. The following procedure is
for the packaged systemd service, with its existing schema-v2 database and
no wallet or mining worker. It does not activate schema v3, supply a restart
anchor, change peers, or alter the network profile. Storage migration is a
separate maintenance operation; an old schema-v2 binary cannot reopen a
schema-v3 database. Do not combine the two changes.

### Qualify the exact package before stopping the service

On a trusted Linux release workstation with the target architecture, use a
clean checkout at the full approved commit. The examples use Bash, Git,
GitHub CLI with attestation support, jq, Python 3, binutils, tar and GNU
coreutils. The seed host also needs jq and Python 3. Require a successful Core
validation matrix and package dispatch at that exact source revision. Package
qualification alone does not clear a failed compiler or test job. The default-branch
workflow is dispatched by the release maintainer; do not dispatch it again
if a run already exists for the approved commit.

The [preflight evidence](../research/testnet-upgrade-preflight.md) records the
first candidate check. The [package rehearsal](../research/testnet-package-rehearsal-2026-12-04.md)
records a switch and rollback on disposable copies of public testnet history.

```bash
set -euo pipefail
REVISION=APPROVED_FULL_COMMIT
RUN_ID=APPROVED_WORKFLOW_RUN_ID
CORE_RUN_ID=APPROVED_CORE_VALIDATION_RUN_ID
MACHINE=$(uname -m)
test "$(git rev-parse HEAD)" = "$REVISION"
test -z "$(git status --porcelain)"
case "$MACHINE" in x86_64|aarch64) ;; *) exit 1 ;; esac
STAGE=$(mktemp -d)
gh run view "$CORE_RUN_ID" --repo cupidthecat/cupidcoin \
  --json workflowName,headSha,headBranch,event,status,conclusion,jobs > "$STAGE/core-run.json"
jq -e --arg revision "$REVISION" '
  .workflowName == "Core validation" and .headSha == $revision and
  .headBranch == "main" and (.event == "push" or .event == "workflow_dispatch") and
  .status == "completed" and .conclusion == "success" and
  ([.jobs[].name] | sort == ["Clang sanitizers", "GCC", "GCC ARM64"]) and
  all(.jobs[]; .status == "completed" and .conclusion == "success")
' "$STAGE/core-run.json" >/dev/null
gh run view "$RUN_ID" --repo cupidthecat/cupidcoin \
  --json workflowName,headSha,headBranch,event,status,conclusion,jobs > "$STAGE/run.json"
jq -e --arg revision "$REVISION" '
  .workflowName == "Linux testnet packages" and
  .headSha == $revision and .headBranch == "main" and
  .event == "workflow_dispatch" and .status == "completed" and
  .conclusion == "success" and
  ([.jobs[] | select(.name == "Package Linux x86_64" or
                     .name == "Package Linux aarch64" or
                     .name == "Attest the default-branch packages")] |
   length == 3 and all(.status == "completed" and .conclusion == "success"))
' "$STAGE/run.json" >/dev/null
gh run download "$RUN_ID" --repo cupidthecat/cupidcoin \
  --name "linux-$MACHINE" --dir "$STAGE/package"
NAME="cupidcoin-testnet-v1-linux-$MACHINE-${REVISION:0:12}"
ARCHIVE="$STAGE/package/$NAME.tar.gz"
(cd "$STAGE/package" && sha256sum "$NAME.tar.gz" | cmp - SHA256SUMS)
gh attestation verify "$ARCHIVE" --repo cupidthecat/cupidcoin \
  --signer-workflow cupidthecat/cupidcoin/.github/workflows/testnet-packages.yml \
  --source-ref refs/heads/main --source-digest "$REVISION" \
  --deny-self-hosted-runners | tee "$STAGE/attestation.txt"
python3 contrib/testnet_package.py "$ARCHIVE" --revision "$REVISION" \
  --source-date-epoch "$(git show -s --format=%ct "$REVISION")" \
  --require-disk-history \
  > "$STAGE/local-qualification.json"
jq -e --arg revision "$REVISION" --arg target "linux-$MACHINE" '
  .source_revision == $revision and .target == $target and
  .package_layout == 2 and
  (.binary_sha256 | keys == ["bin/cupidcoin", "bin/cupidcoin-history"])
' "$STAGE/local-qualification.json" >/dev/null
for report in "$STAGE/package/qualification.json" "$STAGE/local-qualification.json"; do
  jq -e '
    .history_archive | .profile == "regtest" and .block_records == 3 and
    .verified_without_commitment == true and .verified_with_commitment == true and
    .rejected_wrong_commitment == true and .restored_and_node_verified == true and
    .disk_verified_without_commitment == true and
    .disk_verified_with_commitment == true and .disk_rejected_wrong_commitment == true and
    .disk_scratch_clean == true and .disk_location_matches == true and
    .rejected_wrong_body_checksum == true and .recovered_source_body == true
  ' "$report" >/dev/null
  jq -S '{source_revision,target,package_layout,binary_sha256,verified_genesis,elf_runtime}' \
    "$report" > "$report.identity"
done
cmp "$STAGE/package/qualification.json.identity" "$STAGE/local-qualification.json.identity"
sha256sum "$ARCHIVE"
```

The verifier checks member names and types, metadata and both binary digests
before executing the packaged programs in disposable directories. It verifies
all three genesis identities and exercises history export, verification,
restore and direct block-body recovery. Require both reports to pass these
checks. Each run mines its own disposable regtest fixture, so compare the
binary and profile identities across the reports. Keep both reports with
their block and archive digests, the archive and checksum, the attestation
result, both workflow run IDs and the exact source revision outside the seed
host. If using published release assets instead, obtain the tagged
revision and matching attestation and apply the same archive checks. A build
from a different commit, an unsigned PR artifact, or a layout-1 archive does
not qualify for this upgrade.

Transfer the qualified archive to a root-controlled staging path on the seed.
Record the expected SHA-256 from the verified workstation separately from the
uploaded file. On the target, confirm the architecture and runtime, verify
the transferred archive digest, and extract to a new directory on the same
filesystem as the installed package. Run these and the remaining host blocks
in one root Bash session, with the two placeholders replaced by the actual
values. Stop on a failed check; never continue past it by rerunning the block
blindly.

```bash
set -euo pipefail
umask 077
UNIT=cupidcoin-testnet-v1.service
ACCOUNT=cupidcoin-testnet
INSTALL=/opt/cupidcoin-testnet-v1
STATE=/var/lib/cupidcoin-testnet-v1
UNIT_FILE=/etc/systemd/system/$UNIT
ARCHIVE=/path/to/qualified-archive.tar.gz
EXPECTED_SHA256=VERIFIED_ARCHIVE_SHA256
printf '%s  %s\n' "$EXPECTED_SHA256" "$ARCHIVE" | sha256sum -c -
uname -m
getconf GNU_LIBC_VERSION
df -h "$INSTALL" "$STATE" /var/backups
systemctl show "$UNIT" -p FragmentPath -p DropInPaths -p User -p Group \
  -p StateDirectory -p MemoryMax -p LimitNOFILE -p UnitFileState
systemctl cat "$UNIT"
test "$(systemctl show -p FragmentPath --value "$UNIT")" = "$UNIT_FILE"
test "$(systemctl show -p User --value "$UNIT")" = "$ACCOUNT"
test "$(systemctl show -p Group --value "$UNIT")" = "$ACCOUNT"
test -f "$UNIT_FILE"
test ! -L "$UNIT_FILE"
test ! -L "$UNIT_FILE.d"
read -r -a DROPINS <<< "$(systemctl show -p DropInPaths --value "$UNIT")"
for dropin in "${DROPINS[@]}"; do
  case "$dropin" in "$UNIT_FILE.d/"*) ;; *) exit 1 ;; esac
  test -f "$dropin"
  test ! -L "$dropin"
done
test -d "$INSTALL"
test ! -L "$INSTALL"
test -d "$STATE"
test ! -L "$STATE"
CANDIDATE=$(mktemp -d /opt/cupidcoin-testnet-v1.candidate.XXXXXX)
tar --extract --gzip --file "$ARCHIVE" --directory "$CANDIDATE" \
  --strip-components=1 --no-same-owner --same-permissions
chmod 0755 "$CANDIDATE" "$CANDIDATE/bin" "$CANDIDATE/licenses"
test -x "$CANDIDATE/bin/cupidcoin"
test -x "$CANDIDATE/bin/cupidcoin-history"
test "$(jq -r .target "$CANDIDATE/BUILD-INFO.json")" = "linux-$(uname -m)"
for binary in cupidcoin cupidcoin-history; do
  expected=$(jq -er --arg path "bin/$binary" '.sha256[$path]' "$CANDIDATE/BUILD-INFO.json")
  printf '%s  %s\n' "$expected" "$CANDIDATE/bin/$binary" | sha256sum -c -
  ldd "$CANDIDATE/bin/$binary"
done
runuser -u "$ACCOUNT" -- "$CANDIDATE/bin/cupidcoin" --version
runuser -u "$ACCOUNT" -- "$CANDIDATE/bin/cupidcoin-history" --help
cmp "$UNIT_FILE" "$CANDIDATE/$UNIT"
```

Review the printed dependencies against the build inventory; any missing
library or symbol version is a failed preflight. This procedure expects the
packaged base unit to match and all operator overrides to be under
`/etc/systemd/system/cupidcoin-testnet-v1.service.d/`. If either assumption
fails, stop and qualify a configuration migration separately. Confirm that
the installation and state are ordinary directories with no external storage
links or nested mounts that would make these copies incomplete. In particular,
retain the existing IPv4 and IPv6 listeners, advertised endpoints, resource
limits, service account and other local settings. Do not replace a public
drop-in with the packaged loopback-only example. Allow enough space for a
complete state backup, two verification clones, the new package and retained
failed-upgrade files; account for WAL growth. On a large chain this can take
substantial space and time.

### Stop, copy and compare

Stop only the named CupidCoin unit and ensure no other process has the data
directory open for writing. Do not copy a running SQLite database as a set of
ordinary files. The backup must include the whole data directory, including
the required marker, legacy block log, database and any remaining sidecars,
pending transactions, fee observations and peer state. An archive of block
bodies alone cannot replace this backup.

```bash
BACKUP=$(mktemp -d /var/backups/cupidcoin-testnet-v1.XXXXXX)
printf 'Rollback directory: %s\n' "$BACKUP"
systemctl cat "$UNIT" > "$BACKUP/effective-unit.txt"
systemctl show "$UNIT" -p FragmentPath -p DropInPaths -p User -p Group \
  -p StateDirectory -p MemoryMax -p LimitNOFILE -p UnitFileState \
  > "$BACKUP/unit-properties.txt"
systemctl stop "$UNIT"
test "$(systemctl show -p ActiveState --value "$UNIT")" = inactive
test "$(systemctl show -p MainPID --value "$UNIT")" = 0
cp -a -- "$STATE" "$BACKUP/state"
cp -a -- "$INSTALL" "$BACKUP/install"
cp -a -- "$UNIT_FILE" "$BACKUP/$UNIT"
if test -d "$UNIT_FILE.d"; then
  cp -a -- "$UNIT_FILE.d" "$BACKUP/$UNIT.d"
fi
sync -f "$BACKUP"
OLD_CHECK=$(mktemp -d /var/lib/cupidcoin-testnet-v1.old-check.XXXXXX)
NEW_CHECK=$(mktemp -d /var/lib/cupidcoin-testnet-v1.new-check.XXXXXX)
for check in "$OLD_CHECK" "$NEW_CHECK"; do
  cp -a -- "$BACKUP/state/." "$check/"
  chown --reference="$STATE" "$check"
  chmod --reference="$STATE" "$check"
done
schema() {
  runuser -u "$ACCOUNT" -- python3 -c 'import pathlib, sqlite3, sys
uri = (pathlib.Path(sys.argv[1]) / "chainstate.sqlite").as_uri() + "?mode=ro"
db = sqlite3.connect(uri, uri=True, timeout=5)
print(db.execute("PRAGMA user_version").fetchone()[0])' "$1"
}
test "$(schema "$OLD_CHECK")" = 2
test "$(schema "$NEW_CHECK")" = 2
runuser -u "$ACCOUNT" -- "$INSTALL/bin/cupidcoin" \
  --network testnet-v1 --datadir "$OLD_CHECK" verify > "$BACKUP/old-verify.json"
runuser -u "$ACCOUNT" -- "$CANDIDATE/bin/cupidcoin" \
  --network testnet-v1 --datadir "$NEW_CHECK" verify > "$BACKUP/new-verify.json"
test "$(schema "$OLD_CHECK")" = 2
test "$(schema "$NEW_CHECK")" = 2
for result in old new; do
  jq -e '.network == "testnet-v1" and .recovered_tail == false' \
    "$BACKUP/$result-verify.json" >/dev/null
  jq -S '{network,height,tip,chainwork,utxos,stored_blocks,mempool,recovered_tail}' \
    "$BACKUP/$result-verify.json" > "$BACKUP/$result-state.json"
done
cmp "$BACKUP/old-state.json" "$BACKUP/new-state.json"
cat "$BACKUP/new-state.json"
```

The two binaries must independently verify the same stopped snapshot. Do
not test against the only live copy or use `reindex` to repair a failed
comparison. Investigate the failure while retaining the backup. If the
original database and old installation are still untouched, the operator
may restart the original service after checking its state. Keep the backup
separate from both scratch directories. Transfer an additional protected
copy off the host if recovery must survive loss of that host.

### Switch the package and check the service

With the service still stopped, move the old installation aside and publish
the complete staged package. These renames take place under `/opt`; neither
the state directory nor the systemd configuration is replaced. Retain both
the backup and the old installation until the observation window ends.

```bash
test "$(systemctl show -p ActiveState --value "$UNIT")" = inactive
RETIRED="${INSTALL}.retired.${BACKUP##*.}"
test ! -e "$RETIRED"
test ! -L "$RETIRED"
mv -T -- "$INSTALL" "$RETIRED"
mv -T -- "$CANDIDATE" "$INSTALL"
sync -f "$INSTALL"
systemctl cat "$UNIT" | cmp - "$BACKUP/effective-unit.txt"
systemctl show "$UNIT" -p FragmentPath -p DropInPaths -p User -p Group \
  -p StateDirectory -p MemoryMax -p LimitNOFILE -p UnitFileState \
  | cmp - "$BACKUP/unit-properties.txt"
systemd-analyze verify "$UNIT_FILE"
STARTED=$(date -u '+%Y-%m-%d %H:%M:%S UTC')
systemctl start "$UNIT"
systemctl is-active --quiet "$UNIT"
PID=$(systemctl show -p MainPID --value "$UNIT")
test "$PID" -gt 0
EXPECTED=$(jq -er '.sha256["bin/cupidcoin"]' "$INSTALL/BUILD-INFO.json")
printf '%s  %s\n' "$EXPECTED" "/proc/$PID/exe" | sha256sum -c -
systemctl show "$UNIT" -p ActiveState -p SubState -p MainPID -p NRestarts \
  -p MemoryCurrent -p MemoryMax -p Result
ss -lntp 'sport = :39454'
journalctl -u "$UNIT" --since "$STARTED" --no-pager -n 50
```

Confirm the listeners belong to the new PID and match the saved service
configuration. The unit file was not changed, so no daemon reload or enable
operation is necessary. If either rename or startup fails, follow the rollback
steps; do not start with a partial installation.

### Observe a bounded window

Record the start time, binary hash, PID, restart count, memory and listeners.
During a defined maintenance observation window (for example, five checks
one minute apart), require the same PID, no new restarts and no errors in the
service journal. Sample resource use against the configured memory and disk
limits. Do not run a second node against the live database. The following
loop terminates rather than polling indefinitely.

```bash
RESTARTS=$(systemctl show -p NRestarts --value "$UNIT")
for sample in 1 2 3 4 5; do
  date -u
  systemctl is-active --quiet "$UNIT"
  test "$(systemctl show -p MainPID --value "$UNIT")" = "$PID"
  test "$(systemctl show -p NRestarts --value "$UNIT")" = "$RESTARTS"
  systemctl show "$UNIT" -p MemoryCurrent -p MemoryMax -p Result
  df -h "$STATE"
  ss -lntp 'sport = :39454'
  journalctl -u "$UNIT" --since "$STARTED" --no-pager -n 50
  if test "$sample" -lt 5; then sleep 60; fi
done | tee "$BACKUP/observation.txt"
```

From a different host with the qualified binary and matching source checkout,
run a fresh, finite peer probe. For example, provide the seed's two published
addresses as arguments in place of `PUBLIC_IPV4` and `PUBLIC_IPV6`.

```bash
if python3 contrib/check-testnet-peers.py /path/to/qualified/bin/cupidcoin \
    PUBLIC_IPV4:39454 '[PUBLIC_IPV6]:39454' --network testnet-v1 \
    --max-passes 8 --max-blocks 64 --max-bytes 16777216 --max-time-ms 10000 \
    --compare-ancestry > post-upgrade-peers.json; then
  probe_status=0
else
  probe_status=$?
fi
printf '%s\n' "$probe_status" > post-upgrade-peers.exit
```

Save the report and exit status with the pre-upgrade verification evidence.
Check that both reachable listeners serve independently verified history and
that their views agree or have compatible ancestry. On a quiet network the
expected result is the pre-upgrade tip; on an advancing network compare work
and ancestry and investigate divergent views. An incomplete probe (exit 2)
is not proof of a bad chain; it is missing qualification evidence. A completed
probe of two addresses on the same host is a dual-stack interoperability test,
not evidence of independent operators. Repeat the bounded comparison with
separately administered peers when available and record their administration,
revision and observed histories. Five samples and these probes establish only
the observed window, not sustained uptime or network independence.

### Roll back if qualification fails

Keep the record of the failed upgrade and stop the same unit. Retain the
post-upgrade data and installation under distinct names. The restore below
uses a new clone of the complete stopped backup, even if only the binary
appeared to fail. This avoids opening a potentially changed database with an
older executable. Confirm the rollback directory is the one recorded above,
not a backup from a different maintenance window. If the service accepted
new blocks or pending payments since the snapshot, restoring it rolls local
state back to that point. Record the newer tip and pending state when safely
available, preserve the failed directory and reconcile newer valid history
by resynchronizing or independently importing it. Do not promise that pending
transactions or blocks unavailable from other peers will be recovered.

If a previous shell exited on a failed command, start a new root Bash session
and set the recorded backup path explicitly. Do not run this block unless the
operator has chosen rollback and the stopped backup and its verification
records are complete.

```bash
set -euo pipefail
umask 077
UNIT=cupidcoin-testnet-v1.service
ACCOUNT=cupidcoin-testnet
INSTALL=/opt/cupidcoin-testnet-v1
STATE=/var/lib/cupidcoin-testnet-v1
UNIT_FILE=/etc/systemd/system/$UNIT
BACKUP=/var/backups/cupidcoin-testnet-v1.RECORDED_SUFFIX
systemctl stop "$UNIT"
test "$(systemctl show -p ActiveState --value "$UNIT")" = inactive
test "$(systemctl show -p MainPID --value "$UNIT")" = 0
test -d "$BACKUP/state"
test -d "$BACKUP/install"
test -f "$BACKUP/old-state.json"
systemctl cat "$UNIT" | cmp - "$BACKUP/effective-unit.txt"
RESTORE_STATE=$(mktemp -d /var/lib/cupidcoin-testnet-v1.restore.XXXXXX)
RESTORE_INSTALL=$(mktemp -d /opt/cupidcoin-testnet-v1.restore.XXXXXX)
cp -a -- "$BACKUP/state/." "$RESTORE_STATE/"
cp -a -- "$BACKUP/install/." "$RESTORE_INSTALL/"
chown --reference="$BACKUP/state" "$RESTORE_STATE"
chmod --reference="$BACKUP/state" "$RESTORE_STATE"
chown --reference="$BACKUP/install" "$RESTORE_INSTALL"
chmod --reference="$BACKUP/install" "$RESTORE_INSTALL"
runuser -u "$ACCOUNT" -- "$RESTORE_INSTALL/bin/cupidcoin" \
  --network testnet-v1 --datadir "$RESTORE_STATE" verify > "$BACKUP/rollback-verify.json"
jq -S '{network,height,tip,chainwork,utxos,stored_blocks,mempool,recovered_tail}' \
  "$BACKUP/rollback-verify.json" > "$BACKUP/rollback-state.json"
cmp "$BACKUP/old-state.json" "$BACKUP/rollback-state.json"
FAILED_STATE="${STATE}.failed.${BACKUP##*.}"
FAILED_INSTALL="${INSTALL}.failed.${BACKUP##*.}"
test ! -e "$FAILED_STATE"
test ! -L "$FAILED_STATE"
test ! -e "$FAILED_INSTALL"
test ! -L "$FAILED_INSTALL"
mv -T -- "$STATE" "$FAILED_STATE"
if test -e "$INSTALL"; then mv -T -- "$INSTALL" "$FAILED_INSTALL"; fi
mv -T -- "$RESTORE_STATE" "$STATE"
mv -T -- "$RESTORE_INSTALL" "$INSTALL"
sync -f "$STATE"
sync -f "$INSTALL"
systemd-analyze verify "$UNIT_FILE"
systemctl start "$UNIT"
systemctl is-active --quiet "$UNIT"
ss -lntp 'sport = :39454'
journalctl -u "$UNIT" --no-pager -n 30
```

If the saved effective configuration no longer matches, keep the service
stopped and review the change against the backed-up unit and drop-ins before
restoring it. This upgrade intentionally leaves them alone; do not overwrite
an unrelated configuration change automatically. If any restore rename fails,
retain the named directories and finish restoring the matching pair before
starting. Recheck the old executable digest and repeat the bounded monitoring
and external probe. Remove scratch copies and retired packages only after the
operator has accepted the result and retained an appropriate backup.

## Operate an independent peer

Use your own host, service account, private data directory and verified
release. Select more than one independently operated numeric destination
when they are available. For example, replace the placeholders below with
reachable addresses supplied by their operators:

```sh
bin/cupidcoin --network testnet-v1 --datadir "$HOME/testnet-v1-peer" run \
  --connect SEED_IPV4:39454 \
  --connect SECOND_OPERATOR_IPV4:39454 \
  --sync-only THIRD_OPERATOR_IPV4:39454 \
  --discover-port 39454 --remember-discovered-peers
```

Use `--sync-only` for a separately chosen pull route that should never receive
your node's outbound transaction, address or block offers. Retain that route
in the service configuration; it is not promoted into the full-relay cache.
The selected node still fully validates all received blocks. See the
[pull-only peer design](../research/sync-only-peers.md) for the limits.

To serve other operators, add your own numeric listener and a matching
`--advertise` endpoint as described above, and verify that an external peer
can connect before advertising. A seed does not need the wallet or mining
worker enabled. Share the numeric endpoint and software revision with other
operators. Multiple processes under one administrator, or two addresses of
the same server, do not count as independently operated seeds.

Health and shutdown use ordinary systemd commands. Stop the service before
running `verify` against its own database or taking a filesystem backup.
Restart the service after verification. Retain the complete state directory
when upgrading or temporarily removing the service.

```sh
sudo journalctl -u cupidcoin-testnet-v1.service -n 30
sudo systemctl stop cupidcoin-testnet-v1.service
sudo -u cupidcoin-testnet /opt/cupidcoin-testnet-v1/bin/cupidcoin \
  --network testnet-v1 --datadir /var/lib/cupidcoin-testnet-v1 verify
sudo systemctl start cupidcoin-testnet-v1.service
```

## Export and restore chain history

For an offline chain-history export, stop the node and run
`cupidcoin-history export PROFILE SOURCE-DIRECTORY ARCHIVE` as the node's
data owner. Use an existing owner-controlled destination parent and a new
writable archive path. In the tar package the utility is under `bin/`; the
service installation above places it under `/opt/cupidcoin-testnet-v1/bin/`.
Keep its reported commitment independently. Use
`cupidcoin-history verify PROFILE ARCHIVE EXPECTED-COMMITMENT` and
`cupidcoin-history restore PROFILE ARCHIVE NEW-DIRECTORY EXPECTED-COMMITMENT`
to check and restore it. Restore requires a new directory. This utility does
not back up wallet keys, pending transactions or peer state, and does not prune
history. See [archive design and limitations](../research/verified-history-archive.md).

Use `cupidcoin-history audit-supply PROFILE ARCHIVE EXPECTED-COMMITMENT`
to reconcile selected issuance against the independently replayed UTXO set.
For a disk-backed replay, use
`cupidcoin-history audit-supply-disk PROFILE ARCHIVE SCRATCH-PARENT EXPECTED-COMMITMENT`.
Both require the complete archive and its independently retained commitment.
The report gives amounts in atomic units. Unclaimed reward includes unused
subsidy and fees together. Verified losing branches do not contribute to
selected supply. [Supply accounting](../research/zcash-protocol-comparison.md#supply-reconciliation)

## Compare public peer views

From a source checkout on Linux or WSL, use a trusted node executable and
one to eight explicitly selected numeric endpoints:

```sh
python3 contrib/check-testnet-peers.py /path/to/cupidcoin 45.56.117.237:39454
```

Add other independently operated endpoints to compare their views. The
probe creates a separate temporary node directory for each address, resumes
bounded `sync` passes in fresh processes, and runs `verify` before reporting
the selected height, tip and accumulated work. It never opens your running
node's data directory or creates a wallet. Scratch data is removed when the
probe exits normally. Use a Linux filesystem with enough temporary disk space.

By default each peer receives up to eight passes of 64 blocks, 16 MiB of
protocol charges and ten seconds each. Set `--max-passes`, `--max-blocks`,
`--max-bytes` or `--max-time-ms` to adjust these finite budgets. Each child
process also has a 60-second timeout, including the final full verification.
A limited pass with no newly accepted blocks ends the attempt early. The
report includes timestamps, per-pass progress and any incomplete reason.

Set `--min-height HEIGHT` when you have independently verified a height the
peers should already serve. A peer below that floor still reports its
verified height, tip and work, with reason `below_minimum_height`. The probe
exits 2 even if all low-height views agree. The default floor is zero.
Use `--compare-ancestry` to include the ancestry comparison of fully verified
views even when one falls below the floor.

Exit code 0 means all requested peers supplied a complete synchronization
view at the required height and the verified selected tips agree, or a
single peer completed at the required height.
Exit code 2 means at least one view was incomplete or failed. Exit code 3
means all completed but their verified views differed. Each observation is
limited to the history obtained from that endpoint during its own time
window. A peer may withhold newer blocks; different valid tips can also
reflect normal block production or a reorganization between probes. See
[peer probe design](../research/testnet-peer-probe.md) for interpretation.
The [two-host testnet record](../research/public-testnet-two-hosts-2026-12-04.md)
includes public IPv4 and IPv6 probes and a restart without a configured seed.

With a node executable that supports `chain-anchors`, add
`--compare-ancestry` to distinguish compatible prefixes from conflicting
observed branches. The report includes the block identifiers compared at
each pair's shared height. Different tips still give exit code 3; an
incomplete comparison gives exit code 2. Allow space for all requested
scratch databases at once. The ordinary probe deletes each database
before contacting the next peer.

See the source checkout's `docs/test-node-guide.md` for creating a separate
wallet and running a mining worker on your own node. Add `--announce-blocks`
alongside `--connect` to offer accepted blocks to a reachable peer. This works
with an outbound-only miner. The receiving peer requests the body after
checking the header against its own chain and can then serve it to other
nodes. Both nodes need a build that supports block offers. Historical catch-up
uses ordinary synchronization.
