# Independent test-network peer probes

Bitcoin Core's [getblockchaininfo](https://bitcoincore.org/en/doc/30.0.0/rpc/blockchain/getblockchaininfo/)
exposes the height, identifier and accumulated work of the fully validated
selected chain separately from header progress. CupidCoin's existing `info`
and `verify` commands expose the selected chain fields. The operator probe
uses those fields after ordinary peer synchronization and full verification.
It does not add a wire message that trusts a peer's assertion of its tip.

Each explicit numeric endpoint is given a separate empty node directory on
the local Linux filesystem. The probe contacts only that endpoint, preserves
the directory across its bounded synchronization passes, and invokes a fresh
process for each pass and for verification. IPv4-mapped IPv6 endpoints are
normalized before duplicate detection. The probe neither discovers other
peers nor accepts a mainnet profile. If synchronization or verification
fails, the report contains progress and the reason for stopping. Completed
verification records the selected height, tip and locally accumulated work.
An optional `--min-height` makes a below-floor result incomplete while
retaining the verified view for comparison. The floor belongs to the
operator's probe and has no effect on peer or consensus rules.

Two addresses can belong to the same operator, and matching views do not
prove that a more-work chain is absent. [Heilman et al., Eclipse Attacks on
Bitcoin's Peer-to-Peer Network (USENIX Security 2015)](https://www.usenix.org/conference/usenixsecurity15/technical-sessions/presentation/heilman)
show why a restricted view of peers can matter even when chain validation is
correct. Operators should select separately controlled endpoints. The probe
observations are sequential, so a valid difference can result from an
extension or reorganization between observations. A peer that offers a
different branch during successive passes may leave the local observer on
its earlier, higher-work branch. Agreement refers only to the selected
chains obtained during these observations, not simultaneous remote tips or
network-wide availability. The probe reports differences for investigation;
it does not choose a peer by height or modify any node configuration.

## Comparing ancestry

With `--compare-ancestry`, the probe retains the separate verified databases
until the comparison finishes. Like Bitcoin Core's
[`getblockhash`](https://bitcoincore.org/en/doc/27.0.0/rpc/blockchain/getblockhash/),
the local `chain-anchors TIP HEIGHT...` command returns selected-chain block
identifiers by height. It requires the previously observed tip and accepts
one to eight distinct heights, rejecting a changed tip or an invalid height.
The probe also checks the returned network, height and accumulated work
against its verified view.

Each pair is compared at the smaller of the two verified heights. Equal
identifiers establish a shared prefix, or identical tips if the heights
also match. Different identifiers establish conflicting observed branches.
The report records both identifiers and the comparison height. There are
at most 28 pairs and seven additional local node invocations. No new peer
messages are needed.

The optional ancestry report distinguishes `agreement`, `compatible_prefixes`,
`conflicting_forks`, `single_peer` and `incomplete`. Differing tips give exit
code 3 when every requested view passes the probe. A failed lookup or a view
below the height floor gives exit code 2. Fully verified below-floor views
still take part in the comparison. Without the option the
original report format and sequential scratch cleanup are unchanged.
The option requires a node executable that supports `chain-anchors`.
Its peak scratch storage may be the sum of all eight peer databases.
These are historical observations, not simultaneous measurements of
remote tips or proof of operator independence.

The per-pass byte allowance is protocol accounting rather than a physical
disk or memory quota. Stored bodies, indexes, undo records and SQLite
journals consume additional space. A full verification still scans the
retained history, and temporary-directory cleanup cannot be guaranteed
after a hard kill. The probe is intended for modest test chains and is not a
continuous monitoring daemon. Increasing the budgets increases resource
use. No invocation has authority to allocate or spend coins.

The regression fixture uses separate real regtest services, including an
IPv6 listener. It checks identical fully verified views, a shared prefix,
conflicting branches at equal and unequal heights, rejected anchor queries,
limits, unreachable peers, wrong-network peers and duplicate numeric aliases.
The fixture also checks exact-height success, below-floor agreement and a
below-floor compatible prefix. The test uses local infrastructure.

## Public observation, December 3, 2026

The Linux x86-64 [preview 5 release](https://github.com/cupidthecat/cupidcoin/releases/tag/testnet-v1-linux-preview.5)
was downloaded again and verified against its GitHub build provenance,
including the workflow and full source revision
`04dea14b3034df3c96d20e1b08067bda0acbe592`. Its archive SHA-256 was
`9a3c823ac0f517775927aced11eff592cf9a06abc12d03c66792a9cec421b21b`;
the extracted executable SHA-256 was
`ce3b67d2c9b439f4f79c4dd6204ea6c8cb15e3d2e13ef1f99a2e7bd25b4a4e47`.

At 18:46 UTC, a WSL 2 observer used the extracted executable to probe
`45.56.117.237:39454`. Four passes with a four-block limit accepted
4, 4, 4 and 2 blocks. Full verification returned the same height-14 tip
as the earlier [public payment record](public-testnet-wallet-2026-12-03.md),
with accumulated work `0x329dd`. The observation took 3.438 seconds,
including process startup and verification. The [JSON result](../benchmarks/testnet-peer-probe-2026-12-03.json)
records the exact tip and pass charges. The seed and observer have the same
operator, and this was a single public endpoint; the result therefore has
status `single_peer`. It adds no evidence of independent operators or
sustained mining.
