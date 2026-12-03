# Disk-selected state

The experimental `--disk-selected-state` option opens an existing activated schema-v3 directory without a resident selected UTXO map or historical transaction-ID set. It changes no block, signature, network or chain-selection rule. Schema v2 and ordinary schema-v3 operation remain unchanged. Stop the node before changing startup options; the option cannot create or activate a database.

```sh
cupidcoin --network testnet-v1 --datadir DIRECTORY --disk-selected-state info
cupidcoin --network testnet-v1 --datadir DIRECTORY --disk-selected-state verify
```

The authenticated tree is derived from canonical replay or an independently retained local restart prefix followed by validated suffix records. Startup streams both key domains in canonical order and checks every corresponding materialized SQL row, including exhaustion of both SQL streams. It retains only the selected cardinalities. Scoped point lookups compare the SQL materialization with the verified selected root.

Block acceptance independently validates the candidate against its parent root. Direct changes compare spent values, new-key absence and history membership with the old selected state. Winning forks still reconstruct the exact disconnect/connect suffix and prepare the pending pool. The prospective selected overlay refers to the immutable old root. Every changed key is checked against the SQL materialization, the independent overlay and the new root before commit. Selected counts and chain metadata are published only after acknowledgement. An uncertain commit requires reopening; no speculative counts become visible.

Owner queries cannot establish completeness from the SQL secondary index alone. This mode walks the authenticated coin domain and merges matching leaves against the ordered SQL owner query. Full enumeration also checks SQL exhaustion. An early stop checks the consumed prefix. The traversal charges every visited node, including unrelated owners' leaves. Payment preparation uses the existing caller budgets and one additional shared experimental cap of 8,192 node visits and a cooperative 500 ms deadline across the entire owner request. Balance and watch pagination use that same experimental cap across all owners. A refused request returns no partial balance or payment and leaves the store usable. These limits do not preempt an individual storage read.

An authenticated owner-oriented index is required before this mode can serve large wallets: the scan can exhaust its budget even for an empty owner. Header, arrival, active-height and branch-root metadata still grow with retained history; selected reorganizations allocate paths and distinct touched keys. Explicit full verification, reindex and history export still build a resident reference replay. Orphan collection is not pruning of accepted history. No default or retention policy changes here.

The regression suite covers signed forks in both directions, stale restart prefixes, pending recovery, fee observation, payment selection, streamed state counts, archive export, missing and extra materialized rows, absent-owner work accounting, commit veto and lost WAL acknowledgement. Benchmark modes `open-disk-selected` and `open-disk-selected-anchor` compare fresh-process startup against the same signed fixture. The fixture's one surviving UTXO does not measure a growing live set.
