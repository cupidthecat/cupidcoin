# Prepare pending transactions before committing a selected block

Recorded: December 2, 2026. [Issue #27](https://github.com/cupidthecat/cupidcoin/issues/27) covers a publication-order defect in source `cf6841d5e6bf53319ddc66dfc741a391fae3d6dd`. This change concerns local policy and failure recovery; it changes no transaction encoding, block-validity rule or network parameter.

## Failure in the previous ordering

At the audited revision, `Node::accept_block` gathers the existing pending transactions and payments from disconnected blocks before committing. It then persists and publishes the selected chain, calls `filter_pending` against the new ledger, and assigns the resulting pending state. Filtering allocates transaction copies, policy scores and temporary input sets and performs cryptographic validation. A C++ allocation failure during this work can therefore leave the chain at its committed new tip while the live pending set still describes the old tip.

A repeated call with the same block returns the known-block result and does not repeat filtering. A confirmed or conflicting payment can remain pending and cause later mining to fail. Reopening filters the older mempool file, but cannot recover a disconnected payment that was never written to that file. This is distinct from failure to persist the mempool file after an otherwise coherent live update.

The new regression reproduces the defect against the previous library: it arms a C++ allocation failure as SQLite commits, observes the committed selected tip, and rejects the stale pending membership. The same test must pass against the repaired implementation. The exact source, library identity and results belong in the validation record; this negative control does not model arbitrary disk or power failures.

## Prospective selected state

The chain's synchronous persistence callback now receives an immutable `CoinView` and height for the state that will be selected after publication. An active-tip extension borrows the current ledger and overlays its already validated sparse delta. A winning fork borrows the already reconstructed and validated fork state. A losing branch exposes the unchanged selected state. Neither the view nor its borrowed storage may escape the callback; returned coins are owned values.

The active-tip view resolves newly created coins, hides consumed parent coins, and preserves both existing and newly accepted transaction identifiers. Its emptiness check includes transaction history. It does not create another complete ledger. Existing fork reconstruction still does, and headers, undo records and the selected ledger remain resident.

Before `Chainstate::commit`, the node filters the candidates through this prospective view and prepares the entire replacement policy state. Candidate priority remains existing pending payments first, then disconnected payments in ancestor-to-tip order. Admission still requires confirmed, nonconflicting inputs and uses the existing fee and capacity policy. `CoinViewError` remains an operational failure rather than evidence that a payment is invalid. At the largest representable selected height, the result is empty because no next block height exists; this preserves the previous policy outcome without overflowing an integer.

Only after the durable chain commit and allocation-free chain publication succeed does the node move the prepared policy state into place. A compile-time assertion requires nonthrowing move assignment for the complete `PendingState`. Its vectors use their ordinary equal allocators. The C++ specification makes vector move assignment's exception guarantee depend on allocator traits, so a later allocator or member change must not silently weaken this boundary ([vector overview](https://eel.is/c++draft/vector.overview), [allocator-aware container requirements](https://eel.is/c++draft/container.alloc.reqmts)). Tests also arm allocation failure across actual publication; the type trait alone would not prove every surrounding operation safe.

This is a synchronous, single-node operation. It does not introduce concurrent access to the ledger or make unrelated storage engines participate in one transaction.

## The mempool file remains a separate publication

After the live chain and pending state agree, the node writes `mempool.dat`. An I/O error reports that the block was saved and leaves the live state coherent. Allocation failure during that serialization may still propagate as `std::bad_alloc`. Retrying the known block does not promise to repeat the file write.

On restart, an older file is filtered against the committed ledger. Surviving payments remain usable, but an unsaved payment recovered from a disconnected branch may need rebroadcast. The tests require that behavior explicitly instead of claiming the SQLite chain commit made pending transactions durable. Wallet transaction records, relay and any stronger pending-state durability contract require their own design.

Rolling back the live chain after a successful database commit would restore disagreement with durable state. Catching an allocation failure and retaining the old pending set would preserve the original defect. Preparing another whole ledger would add history-dependent memory cost without being necessary: the validated sparse delta already defines the prospective active-tip state.

## Validation boundaries

The dedicated Linux test executable captures its own SQLite connection and installs a commit hook. The hook changes only test allocation state or returns a commit veto; it executes no SQL. SQLite documents that these callbacks are non-reentrant, that returning zero allows commit to continue, and that a nonzero result converts commit to rollback ([SQLite commit hook](https://www.sqlite.org/c3ref/commit_hook.html)). A separate read-only connection checks the durable tip after the operation returns.

The tests cover confirmation, conflicting spends, losing branches, a winning reorganization, priority for existing pending payments, and recovery of disconnected payments. A bounded sweep fails allocations before commit and compares the complete old ledger, arrival order, pending identifiers and file bytes. The postcommit control checks the new live state, known-block retry, subsequent mining, restart and rebroadcast. Commit veto and file-publication errors exercise separate failure paths. A test-only link wrapper fails directory synchronization after the pending file is renamed; production code contains no such switch.

Consensus tests independently specify prospective coins, consumed and intermediate outputs, transaction history, selected height, history-only state and owning-value lifetime. The existing 8,192-coin allocation budget also exercises the prospective view, so adding it cannot hide a full copy of untouched coins. The terminal-height guard is source-reviewed; constructing a valid chain at that height is not represented as an executed test.

These checks do not inject failures into the C allocators used by SQLite or OpenSSL, prove power-loss behavior, bound all reorganization work, or constitute independent consensus review. Full compiler and sanitizer results, the negative control and any test-harness corrections are recorded in `docs/validation.md`.

## Recovering the pending file

Each restart reads at most 8 MiB into a byte buffer and checks up to 256 length-prefixed records. The node keeps a span for each record. It decodes the transactions in file order and releases each candidate after applying the usual admission rules. This bounds the number of decoded candidates held alongside accepted payments. The file buffer, encoding scratch space, SQLite and cryptographic provider memory still contribute to process memory.

An ordinary cached open checks the selected chain and its ledger in one database transaction. A second transaction binds recovery of a nonempty pending file to that tip. For each requested outpoint or historical transaction ID, the durable result must agree with the loaded ledger, including when either reports absence. This matters if the stored tip is identical but a later commit changed a row. When another connection commits after the recovery snapshot has started, every remaining payment sees the earlier state. Only successful completion of that snapshot permits a filtered rewrite. [SQLite snapshot isolation](https://sqlite.org/isolation.html) · [SQLite transaction lifetime](https://sqlite.org/lang_transaction.html).

The restart fixture saves 16 independent one-input payments with increasing fees. A node with two slots reopens the file. Both the previous library at `6a7ac47` and the revised core retain the final two payments. The same GCC test object observed peak counts of 18 and three live signature-sized allocations respectively. It counts 3,309-byte C++ allocations acquired during construction and still live at each allocation. The keys are fresh for each run. The revised test also reopens the filtered file with the default limits and confirms both payments in a regtest block.

A second test changes the last payment's input or historical ID between cached-chain verification and the first recovery read. Deleting that coin, replacing it with a different correctly checksummed amount, and inserting the candidate ID into chain history each abort recovery with both original records intact. Refusing snapshot cleanup after filtering does the same. In a separate run, the writer deletes the input after recovery has read the first payment. Both saved payments still validate in that snapshot. Repairing the fixture restores ordinary restart. The previous library accepted the first between-snapshot change. These tests use a separate local connection in a temporary directory. Comparisons cover keys that recovery requests and provide no authentication against a party that controls the node's files.

Run `ctest --test-dir build -V -R '^(mempool|pending_recovery)$'` on Linux. The two executables report the allocation peak and the snapshot assertions separately.

## When the signature provider fails

Previously, pending reconsideration caught every CupidCoin error except a coin-view failure. A failed hash operation or signature setup could therefore discard an existing payment. The verifier also converted a negative EVP return into a signature mismatch. Pending recovery now catches only an explicit consensus violation from the transaction check. Errors in hashing, provider setup, state access and policy bookkeeping propagate to the owner of the operation.

OpenSSL documents one as verification success, zero as a signature mismatch, and negative values as operational failures. In the pinned provider, the ML-DSA verification workspace allocation can fail and return zero. The default allocator queues a fatal allocation error and EVP can append a generic verification failure above it. The verifier clears the thread error queue immediately before the call, consumes every resulting entry, and reports an operational failure on a negative return or fresh fatal diagnostic. An ordinary zero still rejects the witness. A provider that returns zero on an internal failure without a distinguishing diagnostic leaves the cause ambiguous. These checks depend on the provider and build, so they belong in dependency qualification. [EVP verification](https://docs.openssl.org/3.5/man3/EVP_PKEY_verify/) · [ML-DSA workspace](https://github.com/openssl/openssl/blob/938b2b47eb2a7c2d12fd0f23aa14b560249883ca/crypto/ml_dsa/ml_dsa_sign.c) · [default allocator](https://github.com/openssl/openssl/blob/938b2b47eb2a7c2d12fd0f23aa14b560249883ca/crypto/mem.c) · [EVP error handling](https://github.com/openssl/openssl/blob/938b2b47eb2a7c2d12fd0f23aa14b560249883ca/crypto/evp/signature.c).

A paired Linux run linked one test driver against the old and revised libraries. Each fixture saved two signed payments. The driver interrupted only the second verification, restored normal provider behavior, then reopened the directory.

| Second verification | Earlier core at `d96fa66` | Revised core |
| --- | --- | --- |
| Message-verification setup returned zero | Rewrote file, recovered one | Aborted, recovered both |
| EVP returned unsupported operation (−2) | Rewrote file, recovered one | Aborted, recovered both |
| Provider workspace allocation failed | Rewrote file, recovered one | Aborted, recovered both |

The static-library test refuses one system allocation of at least 32 KiB during the real verifier call. The pinned provider returns zero and places `ERR_R_MALLOC_FAILURE` in the queue. The other two failures use test executable link wrappers. A separately altered signature is rejected even when an unrelated fatal error was queued before verification. A live block extension also stops before commit if the second pending verification returns a local error. Retrying the same block after restoring the provider succeeds. Only the test binary links the wrappers. Run `ctest --test-dir build -V -R '^provider_failure$'` to exercise these boundaries. A shared OpenSSL build omits interception of the provider's system allocator.
