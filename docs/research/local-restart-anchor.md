# Locally authenticated restart anchors

Schema v3 authenticates branch state using persistent content-addressed trees. A root read from the database alone cannot establish that its contents represent a valid chain. The ordinary startup path therefore validates retained block bodies and compares their computed roots and undo records. This is also the default when no restart anchor is supplied.

## Operator-held commitment

After independently validating a local chain, an operator can retain a small commitment separately from the database. It covers the complete local block-arrival prefix, including accepted competing branches, not merely the selected chain. It is not a consensus field, a peer message, an externally endorsed checkpoint, or a mechanism for bootstrapping a new node without consensus validation.

With `H` denoting the existing SHA3-384 domain-separated hash encoding, the transcript starts with `H("CupidCoin/restart-prefix/start/v1", consensus_parameters || genesis_id)`. Each fixed-width record commits to the previous digest, block ID, canonical header, body digest, cumulative work, undo digest, undo item count (little-endian 64-bit), and authenticated state root, in arrival order, under `CupidCoin/restart-prefix/record/v1`. The final digest under `CupidCoin/restart-prefix/end/v1` binds the record count and selected tip. The token is the decimal number of non-genesis records, a colon, and the hexadecimal digest. See `RestartCommitment` in `src/chainstate.cpp` and the independently encoded Python transcript in `tests/restart_anchor_cli_tests.py` for the exact field encoding.

Use a stopped schema-v3 node's existing directory:

```sh
cupidcoin --datadir /path/to/node restart-anchor
# Retain the printed token independently of this database and its backups.
cupidcoin --datadir /path/to/node --restart-anchor "$ANCHOR" info
cupidcoin --datadir /path/to/node --restart-anchor "$ANCHOR" run --listen 127.0.0.1:39454
```

Use the same network arguments as for ordinary startup. The option is explicit; the node does not read an anchor from its own database or accept one from a peer. Never substitute a token supplied by an untrusted source. An existing valid anchor can authenticate an older prefix, after which startup fully validates the appended suffix. After verifying the resulting state, the operator can export a newer token. A malformed, mismatched or too-long prefix is rejected. Startup with no anchor retains ordinary validation; `verify` and `reindex` remain available for independent reconstruction. Do not use an older anchor to assert that a database contains every block accepted since that anchor was created.

## Restoration and remaining costs

The authenticated prefix is restored tentatively. SQLite incremental BLOB reads extract only the fixed header and undo count fields rather than allocating the entire historical payload. Header rules and cumulative work are checked. The complete ordered transcript must match before any retained root can be used to validate an appended block. Suffix records follow the ordinary consensus replay path. The selected tree is traversed with canonical encoding, content hash and prefix checks, and its complete ledger is compared with the materialized SQL state. The historical body and undo digests are retained for verified reads on demand.

Unread historical payloads can contain damage that is detected only when accessed or during explicit full verification. A valid anchor is not a backup of those payloads. Missing or corrupt selected nodes or an inconsistent selected ledger prevent startup. SQLite integrity checks, metadata scans, header checks, selected-tree traversal, SQL index checks and resident header/root/ledger state still incur costs that grow with retained history or live state. Incremental BLOB reads do not imply zero disk I/O. This path is not yet a bounded-memory storage architecture or a complete pruning design. It does not change the default storage format.

## Running with omitted bodies

Schema v5 and v6 can open with checked body omissions inside an independently retained
local restart anchor. Supply both startup options on the same command.

```sh
cupidcoin --network regtest --datadir ./node-copy --restart-anchor "$ANCHOR" \
  --allow-omitted-bodies run --listen 127.0.0.1:39444
```

The node checks the omission's arrival, block ID, and body digest and reads
the corresponding header from the retained metadata table. The complete
prefix must match the supplied anchor before any stored root is used.
Selected-tree and SQL checks still run. Each suffix record still requires its
body for full consensus replay.

The node can extend its tip and serve retained bodies. A by-ID request for
a checked omission receives a body-unavailable response. A page request
that needs an omitted body ends that exchange. A reorganization that needs
an omitted body to reconsider disconnected transactions stops before
publishing the winner or changing the pending pool. The service stays
available to other peers. With outbound peers configured, `run` requests
the required body, restores it, and retries the blocked sync through ordinary
validation. Full verification and archive export require the complete bodies.

Direct wallet history, recovery scans, and fee observation accept the same
startup options on a stopped node. On a running node, local RPC reports the
required block ID if a history page or fee observation hits an omission.
Neither query returns a partial result.

To recover omissions ahead of demand, stop the node and use
[`restore-peer`](historical-body-requests.md#recover-a-stopped-node-from-peers)
or [a bound archive](verified-history-archive.md#restore-all-omitted-bodies),
then run ordinary verification. See
[runtime recovery limits](historical-body-requests.md#recover-during-peer-operation)
for the automatic path.

On a disposable public testnet copy, the startup option opened a verified
14-block prefix after two fixture omissions were staged. Ordinary startup
and explicit full verification detected the omissions. The Ohio IPv4 peer
supplied both bodies in 6,516 charged bytes, after which ordinary verification
reproduced the same tip and anchor.

## Running with omitted undo

In schema v6, `--restart-anchor` also admits checked undo omissions within
its prefix. Use `--allow-omitted-bodies` as well when the prefix has missing
bodies. Reads derive missing deltas from the authenticated parent and the
exact accepted body. A node can verify the full history and retry a winning
fork once it has all required bodies. `reindex` restores materialized undo
for an ordinary open. See the [schema v6 format](durable-block-metadata.md#checked-undo-omissions-in-schema-v6).

## Signed-history measurement

`contrib/measure-restart-anchor.py` runs fresh processes against the same schema-v3 signed fixture, alternating ordinary startup, a half-history anchor and a current anchor. Each regular block contains eight signed spends, with one live UTXO. Three samples per mode on x86-64 WSL2, GCC 13.3 Release, OpenSSL 3.5.10 and SQLite 3.54.1 gave these median constructor times:

| Regular blocks | Ordinary | Half-history anchor | Current anchor |
|---:|---:|---:|---:|
| 256 | 652.21 ms | 362.62 ms | 28.27 ms |
| 1,024 | 2,829.93 ms | 1,522.55 ms | 135.74 ms |

The 1,024-block fixture verifies 8,192 signed spends during ordinary startup. Its current anchor reduced measured startup latency by a factor of about 20.8. Constructor peak RSS was approximately 19–20 MB in all three modes; the SQLite allocator peak was about 8.79 MB. Neither result establishes a bound independent of chain length. The fixture has a single surviving coin, not a realistic distribution of UTXOs; caches were uncontrolled, and concurrent development activity was not isolated. These are local measurements, not a production service-level objective.

Raw samples and source/binary digests are in [restart-anchor-2026-12-03.json](../benchmarks/restart-anchor-2026-12-03.json). Reproduce with a Release build that enables benchmarks, for example:

```sh
python3 contrib/measure-restart-anchor.py build/block_body_bench /tmp/restart-results.json
```

## Qualification and public interoperability

The integrated implementation at `9077800d48a2684a9ade1e81e54aafcd436f99c1` passed the five focused GCC Release tests (lazy undo, persistent branches, persistent-branch CLI, restart anchor, restart-anchor CLI) and both restart-anchor tests under Clang 18.1.3 with address and undefined-behavior sanitizers. Signed branch fixtures exercise winning and reverse reorganizations, historical corruption, altered commitments and independently validated suffixes. A separate internal source review found no concrete consensus bypass under the independently retained local-anchor assumption; it is not an external security assessment.

The combined restart and orphan collection implementation at `9f90c12e67dedb9d3ed4d4cc0879c9b0d5b6b8c1` passed all five focused GCC tests again. An added CLI regression checks that independently retained anchors remain valid across deletion of an unreachable node, and that collection cannot be requested with the restart shortcut. Its first fixture was rejected by the branch node length constraint; using a correctly sized malformed orphan row passed the regression without weakening any check.

On December 3, 2026 a fresh local schema-v3 node synchronized from the existing public `testnet-v1` endpoint at `45.56.117.237:39454`, with a 512-block, 64-MiB and 30-second per-pass budget. It received 14 blocks (12,526 charged bytes), fully verified the chain, exported its local commitment, restarted with that commitment, and completed another synchronization pass with no new blocks (890 charged bytes). Explicit verification again returned height 14, 15 UTXOs and tip `00022698ad5379c692e265189b438731abefd73c380916be2b8be305a4b46aead1e9599c222f9808c6d5671ff396060e`. The existing remote service was active with zero recorded restarts; no server files, software or service configuration were changed. The endpoint and the probing node were operated under the same administration. This is a point-in-time interoperability check, not sustained or independent-operator qualification.

## Primary references

- [Bitcoin Core AssumeUTXO design](https://github.com/bitcoin/bitcoin/blob/master/doc/design/assumeutxo.md): distinguishes a snapshot assumption from completed historical verification. CupidCoin's local anchor instead relies on an operator's own previously validated history.
- [SQLite incremental BLOB handles](https://www.sqlite.org/c3ref/blob_open.html) and [incremental BLOB reads](https://www.sqlite.org/c3ref/blob_read.html): bounded field extraction from stored records.
- [SQLite isolation](https://www.sqlite.org/isolation.html), [WAL](https://www.sqlite.org/wal.html) and [integrity pragmas](https://www.sqlite.org/pragma.html): transaction ownership and integrity-check costs; these checks do not establish consensus validity.

The next storage work must bound the resident index and selected-state representation, define retention and recoverability for healthy historical roots, and benchmark signed histories, competing branches and interrupted recovery together. Production defaults require that evidence and independent review.
