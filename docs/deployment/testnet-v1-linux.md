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
node fully verifies the restored chain. Qualification records per-binary SHA-256
and runtime requirements, the archive commitment and the restored tip.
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

## Install a seed node

Compare the archive SHA-256 against the digest from your trusted source or
rebuild the matching revision. Extract it into a new directory. Run the
commands below from the extracted package on a systemd Linux host. For an
existing installation, stop the service before replacing the binary.

```sh
getent passwd cupidcoin-testnet >/dev/null || sudo useradd --system --user-group \
  --no-create-home --shell /usr/sbin/nologin cupidcoin-testnet
sudo install -d -m 0755 /opt/cupidcoin-testnet-v1/bin
sudo install -m 0755 bin/cupidcoin /opt/cupidcoin-testnet-v1/bin/cupidcoin
sudo install -m 0755 bin/cupidcoin-history /opt/cupidcoin-testnet-v1/bin/cupidcoin-history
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

Exit code 0 means all requested peers supplied a complete synchronization
view and the verified selected tips agree, or a single peer completed.
Exit code 2 means at least one view was incomplete or failed. Exit code 3
means all completed but their verified views differed. Each observation is
limited to the history obtained from that endpoint during its own time
window. A peer may withhold newer blocks; different valid tips can also
reflect normal block production or a reorganization between probes. See
[peer probe design](../research/testnet-peer-probe.md) for interpretation.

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
