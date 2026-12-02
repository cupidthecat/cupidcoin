# Mining assembly through a scoped persistent coin view

Recorded: December 2, 2026. [Issue #30](https://github.com/cupidthecat/cupidcoin/issues/30) addresses the whole-ledger copy in `Node::mine` found in source `e34d85ba28da644461206e51f236ccedf4251b17`. The repair is source `dc3c508c6a38cb52f4280fd6804a6a1584c46bd7`. This is a mining-policy and storage integration change; it introduces no consensus or monetary rule.

## Why the existing validator is sufficient

The previous miner copied the complete selected `Ledger` and applied each selected transaction to that copy. The copy made allocation cost grow with every unspent coin and historical transaction identifier, even for a block containing one small payment. The active-tip consensus validator already uses sparse deltas, so that mining copy remained a separate cost.

Current admission and recovery policy accepts confirmed inputs only and reserves each pending input against conflicts. A pending payment cannot spend an output created by another pending payment. Consequently, all selected inputs can be read from one immutable parent snapshot. Mining still needs explicit checks that selected transactions have distinct identifiers and do not spend the same input; independently valid transactions are not automatically valid together.

`check_transaction` and `apply_transaction` share the same transaction preparation routine. The immutable entry point verifies signatures, previous-output ownership and maturity, checked value conservation, historical identifiers and output collisions, and returns the validated fee. A new general batch-validation API or another set of acceptance rules is unnecessary for this policy. Consensus continues to permit valid ordered dependencies within blocks received from other sources.

## Snapshot lifetime and selection

The miner captures the expected selected tip, next height and header ancestry, then enters `Chainstate::with_coin_view`. Its metadata check establishes the database snapshot before candidate validation and rejects a different stored tip, including when the pool is empty. Each candidate gets a fresh score derived from its actual identifier, canonical encoded length plus the four-byte length prefix, and the fee returned by the validator. Cached admission scores are not used for mining rank or reward accounting.

Selection uses the existing exact fee-rate comparison and stable arrival order. It retains the conservative 512-byte allowance for header, count and coinbase framing; that allowance is policy, not a claim about their exact encoded size. Byte and signature limits are checked independently, and a candidate that does not fit is skipped while later candidates remain eligible. Transaction-count enforcement is explicit. Sets of selected identifiers and input outpoints detect cross-transaction duplicates and conflicts. Their size follows the selected workload rather than ledger history.

Only validated selected fees enter the checked reward sum. Candidate transaction bodies are copied into the local block, while the backing view and query state remain inside the callback. Snapshot cleanup must succeed before reward construction, Merkle calculation, nonce search or block acceptance. The complete mined block still passes independent consensus validation and durable acceptance.

SQLite's WAL reader retains a historical snapshot even when another connection commits changes ([isolation](https://www.sqlite.org/isolation.html)). An active reader can also prevent checkpoint completion ([WAL concurrency](https://www.sqlite.org/wal.html#concurrency)). Closing the scope before nonce search prevents that potentially long operation from retaining this reader. It does not impose a general deadline on validation or a bound on WAL size. Transaction errors may end a SQLite transaction automatically; the existing view checks its state and preserves the documented cleanup/error contract ([transaction error handling](https://www.sqlite.org/lang_transaction.html)).

## Deliberate behavior and limits

Fresh scoring revalidates every candidate in the bounded pool, currently at most 256 transactions and 8 MiB of serialized pending data. This includes candidates that selection will later omit. An invalid omitted candidate or a failed lookup can therefore abort mining earlier than in the old code. The tests cover this consequence explicitly. For a valid coherent pool, ranking, ties, selected fees and the existing capacity behavior are preserved.

A missing input remains a consensus rejection; corrupt, unavailable or stale persistent data raises `CoinViewError`. Allocation failures keep their original type. The miner neither skips an operational failure nor falls back to the resident ledger. Failed assembly leaves its candidate local. An unresolved snapshot cleanup makes the node unavailable until reopen, even if a test manually ends that transaction afterward.

Node operations still require serialized access. This change does not supply concurrent mining, asynchronous validation or a public mining RPC. It removes one full-ledger copy while leaving the selected ledger, headers, history identifiers, undo metadata, startup work and fork reconstruction in place. Point reads do not authenticate a database rewritten by an attacker with control of local storage.

## Validation design

Use real ML-DSA payments with different input/output sizes to distinguish fee rate from absolute fee, preserve equal-rate arrival order, and check the exact selected reward. A controlled test replaces valid pending transaction bodies while leaving cached scores stale; mining must derive the new fee, size and identifier. Separate duplicate/conflicting fixtures exercise the selected sets without adding production hooks or private-access macros.

The signature fixture fills 511 signatures, skips a two-input payment, and then accepts a later one-input payment. A different fixture reaches the byte limit while signatures would still fit: it selects 231 large two-input/128-output payments, skips the next large payment, and fits a later small payment. Tests check the actual encoded block size, selected identities, reward and remaining pool. These are boundary regressions, not throughput measurements.

The allocation fixture builds a valid 8,192-UTXO parent and submits one signed payment before enabling a loose 2,048 ordinary-C++-allocation budget around `Node::mine`. An independently prepared nonce-zero header removes nonce-search variability from that guard. The expected ledger and block are assembled outside the guarded operation. The prior core library must fail this same allocation assertion; the repaired miner must succeed and preserve all expected coin/history changes through restart. The guard excludes SQLite/OpenSSL C allocations, allocator overhead and RSS, and does not establish constant total memory use.

Storage regressions corrupt the stored coin after admission, replace or malform the persisted tip, inject an actual SQLite coin-page read error, and deny snapshot cleanup. They check selected state, pending transactions, existing file bytes and stored block count, then exercise repair/reopen and retry. An allocation fault armed at a coin-read boundary must propagate unchanged and release its read transaction. These tests require no committed block or pending-state publication on failed assembly. Runtime results, source identities and the actual negative control are recorded in `docs/validation.md`.
