# Testnet fork recovery across two hosts

On December 4, 2026, two disposable `testnet-v1` nodes on different
providers created competing branches from the verified 14-block public
history. The observer ran on the seed host and the publisher ran on the
Ohio peer. Each used the same attested Linux x86-64 package at
`b6e1806041a449a05b9a522025456fb00affb897`. The executable SHA-256 was
`7b9a291a763f38509e4a8d489e526eb8e100c468fc5a6a81a45335271dab2976`.
[Package attestation](https://github.com/cupidthecat/cupidcoin/actions/runs/47358423330)
[Public peer configuration](public-testnet-two-hosts-2026-12-04.md)

Both nodes downloaded and verified the common chain in fresh directories.
They then mined separately without any peer connections. The observer
made two coinbase-only blocks and the publisher made three. The harness
checked that both forks descended from the common tip and that the
publisher had higher accumulated work. It enabled a one-way connection
from the observer to the publisher through loopback SSH forwards. The
publisher used a loopback listener and had no configured upstream.

## Results

The test was run once with the default chainstate and once with the
optional authenticated branch store, disk-selected state, and indexed
chain metadata on the observer. In both runs, the observer accepted one
block per synchronization pass and verified its selected tip in a fresh
process after each pass.

| Step | Selected height | Selected accumulated work | Sync result |
| --- | ---: | ---: | --- |
| Verify common history | 14 | `0x329dd` | |
| Verify observer's two-block extension | 16 | `0x36337` | |
| Download first competing block | 16 | `0x36337` | `block_limit` |
| Download second competing block | 16 | `0x36337` | `block_limit` |
| Download third competing block | 17 | `0x37336` | `complete` |
| Reindex and verify again | 17 | `0x37336` | |

In each run, the observer selected the publisher's exact verified tip and
retained 19 stored blocks, including the two blocks from the branch it
previously selected. Reindexing preserved the selected view and stored
block count. The indexed run reopened its chain with the indexed mode
again after the reindex.

- [Default chainstate results](data/testnet-wan-fork-recovery-2026-12-04/default.json)
- [Indexed branch state results](data/testnet-wan-fork-recovery-2026-12-04/indexed.json)
- [Public IPv4 probe after both runs](data/testnet-wan-fork-recovery-2026-12-04/public-after.json)

After both runs, a separate observer fetched and verified the same 14-block
chain from both public IPv4 endpoints. The test forks remained isolated.

One operator administered both hosts. This exercise covered branch
download and selection after reconnection through a tunnel. It used two
short, valid forks with coinbase-only blocks. Long outages, concurrent
public relay and operation by independent operators remain open in
[issue #7](https://github.com/cupidthecat/cupidcoin/issues/7).

## Reproduce

Use two authorized Linux hosts with Python 3, the same verified node
package, and SSH keys and host keys already configured. The observer SSH
server must permit loopback-only reverse forwarding. The publisher must
have an unprivileged SSH login and allow local forwarding. The harness
verifies the effective loopback bind before serving the private fork. It
creates and removes its own scratch directories. Set `--observer-user`
if the observer SSH account is root.

```sh
python3 contrib/check-testnet-wan-reorg.py \
  --observer seed-host --observer-user nobody \
  --observer-binary /absolute/path/to/cupidcoin \
  --publisher second-host --publisher-binary /absolute/path/to/cupidcoin \
  --sha256 7b9a291a763f38509e4a8d489e526eb8e100c468fc5a6a81a45335271dab2976 \
  --seed 45.56.117.237:39454
```

## Signed payment follow-up

On December 5, the same harness ran on WSL and the original seed host with
signed Linux x86-64 packages at revision `1844ee30db1136ac7154865fd5c14e7cbcd5d0c3`.
Each run began at verified public height 14. With the public connections
closed, the observer mined twelve private funding blocks and the publisher
verified them through a loopback SSH tunnel. The two nodes then mined
separate branches from private height 26. [Package attestation](https://github.com/cupidthecat/cupidcoin/actions/runs/47543283082)

| Stage | Selected height | Recipient observation |
| --- | ---: | --- |
| Submit reviewed payment | 26 | 1.25000000 test CUP pending, with a 0.00100000 test CUP fee |
| Select observer branch | 28 | Payment confirmed in block 27 |
| Switch to the higher-work publisher branch | 29 | Payment returned to pending, and the older backup found no confirmed receipt |
| Reindex and reopen | 29 | Same selected branch and pending payment |
| Reconfirm and synchronize both nodes | 30 | The second block contained the exact originally signed bytes, and the older backup recovered the confirmed receipt |

The recovered vault stayed suspended and byte-identical during both scans.
The experiment uses disposable test wallets and both hosts are under one
operator. All private blocks and the payment stayed inside the test
directories and loopback tunnels. Both public peers still selected the
original height-14 tip after the trials.
[Default results](data/testnet-wan-fork-recovery-2026-12-04/signed-default.json) ·
[Indexed results](data/testnet-wan-fork-recovery-2026-12-04/signed-indexed.json) ·
[Public peer recheck](data/testnet-wan-fork-recovery-2026-12-04/public-after-signed.json)

Use `--signed-payment` for this scenario. Add `--observer-branch-state`
to run with disk-selected state and indexed metadata. A Linux controller
can use `--local-observer` and its own verified binary in place of
`--observer HOST`. Set `--publisher-user` to drop privileges on a remote
publisher reached through a root SSH login. A WSL controller with mirrored
loopback can select the Windows SSH client with `--ssh-program`. Both
directions require loopback forwarding on the SSH host.

Add `--observer-branch-state` for the second run. The seed is used only
to fetch the base history. Run `contrib/check-testnet-peers.py` separately
to verify the public peers after the exercise.

## Spending the recovered payment

Add `--spend-restored-payment` with `--signed-payment` to extend the trial
through a spend by the restored recipient. The encrypted backup predates
address issuance and contains the same deterministic root. The harness keeps
the original wallet unloaded after issuance and compares the backup's digest
before receipt and after the trial. Scanning also leaves the suspended
restored copy byte-identical.

At private height 30, the restored copy found the reconfirmed 1.25 test CUP
output. The fixture had issued receive index zero once and had issued no
change addresses. The normal recovery command resumed the working copy
with those known bounds. A separate decoder checked that the signed spend
used exactly the recorded transaction ID and output index as its sole input.

The second isolated node accepted the signed transaction over the loopback
tunnel, reopened with it pending, and confirmed it at private height 31.
Both nodes verified the same block and found the original output spent.
The observer also checked that the block contained the exact signed bytes.
The trials passed in both storage modes using the attested `1844ee3` testnet
build. [Restored-spend traces](data/testnet-wan-fork-recovery-2026-12-04/restored-spend.json)
