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
public relay, reorganizations involving payments, and operation by
independent operators remain open in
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

Add `--observer-branch-state` for the second run. The seed is used only
to fetch the base history. Run `contrib/check-testnet-peers.py` separately
to verify the public peers after the exercise.
