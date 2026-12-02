# Coordinated manual peers and shutdown

This decision records issue [#41](https://github.com/cupidthecat/cupidcoin/issues/41). It extends the [inbound scheduler](peer-scheduler-2026-12-02.md) and [numeric endpoints](numeric-endpoints-2026-12-02.md) with one owner for listening, repeated outbound synchronization and shutdown. The scope is manually configured regtest connectivity. Public discovery, independent peer selection, transaction gossip and sustained public-network validation remain open.

## Problem and architectural choice

The existing `serve` command could service several inbound connections, and `sync` could fetch a branch through bounded pages. They could not safely operate on the same Node in separate processes because the data-directory lock deliberately excludes a second owner. Running them on separate threads would also be unsafe: Node, Chain, pending transactions and SQLite ownership form compound transitions. SQLite's [threading modes](https://www.sqlite.org/threadsafe.html) do not serialize those application invariants.

| Approach | Consequence | Decision |
| --- | --- | --- |
| Alternate complete synchronous serve/sync calls | A peer holding a partial response can delay other connections and local shutdown. | Retain the one-shot commands for explicit bounded operations, but share their protocol states with the runtime. |
| Give each peer a Node worker or hold a global Node mutex throughout a connection | Concurrent state requires a larger ownership redesign; a mutex held through network waits preserves the stall. | Do not add concurrent Node access. |
| Incremental socket sessions under one calling-thread owner | Network waits can be interleaved, while a completed validation or persistence unit remains serial. | Implement shared frame, inbound and synchronization states driven by one poll loop. |

The implementation separates `network_io`, `network_sync` and `network_runtime` into private modules. Frame I/O never polls or calls Node. A synchronization session owns its page, progress, counters and errors. The driver schedules sessions and invokes Node only through complete protocol units. Legacy `serve`, `sync_peer` and transaction relay use the shared paths; no duplicate outbound validation algorithm remains.

This ownership choice does not preempt signature verification or disk work. One expensive synchronous unit can still delay every peer. A transport quantum is a bound on admitted socket work between Node calls, not a hard latency or consensus-work guarantee.

## Primary-source comparisons

The Bitcoin Core comparison is pinned to release 32.1 revision `f0de87f040621468b956f01f526a43a010310501`. BIP comparisons are pinned to repository revision `8455d73ddfd763c1057e176d4919b0b061c786f6`; an individual proposal's status and revision are read from that snapshot. No upstream implementation was copied.

| Source | Relevant observation | Effect on this change |
| --- | --- | --- |
| Bitcoin Core [`net.cpp`](https://github.com/bitcoin/bitcoin/blob/f0de87f040621468b956f01f526a43a010310501/src/net.cpp) | Manual connections, automatic outbound roles, netgroups, anchors and feelers have different selection policies; message processing uses an owned peer snapshot and its own synchronization. | A configured endpoint is not evidence of an independent peer. This runtime separates bounded manual scheduling from the future address manager and does not copy Core's threading model. |
| Bitcoin Core [`addrman.h`](https://github.com/bitcoin/bitcoin/blob/f0de87f040621468b956f01f526a43a010310501/src/addrman.h) | A persistent address manager tracks source-dependent new/tried placement and connection history. | A vector of endpoints with retry timers is not a decentralized discovery or eclipse-defense system. |
| [BIP 31](https://github.com/bitcoin/bips/blob/8455d73ddfd763c1057e176d4919b0b061c786f6/bip-0031.mediawiki) | A nonce-bearing pong permits measuring responsiveness and detecting an unavailable connection. | Current sessions have byte-progress and absolute deadlines. Long-lived duplex sessions would need a separately specified liveness exchange. |
| [BIP 130](https://github.com/bitcoin/bips/blob/8455d73ddfd763c1057e176d4919b0b061c786f6/bip-0130.mediawiki) | Negotiated header announcements can remove a block-announcement round trip. | Periodically fetching a peer's tip is not automatic header gossip. Header-first validation is retained without claiming BIP 130 support. |
| [BIP 155](https://github.com/bitcoin/bips/blob/8455d73ddfd763c1057e176d4919b0b061c786f6/bip-0155.mediawiki) | Typed address records cover address families beyond IPv4/IPv6 and specify normalization and bounded encoding. | Local endpoint parsing is kept separate from future advertised-address records, address-source validation and transport capabilities. This change adds no address message. |
| [BIP 324](https://github.com/bitcoin/bips/blob/8455d73ddfd763c1057e176d4919b0b061c786f6/bip-0324.mediawiki) | The specified initial transport uses ephemeral secp256k1 ECDH with ElligatorSwift encoding; versioning leaves room for later schemes. | It is not a post-quantum handshake. CupidCoin's existing checksummed plaintext framing is unchanged, and encrypted peer transport remains a separate design task. |
| Heilman, Kendler, Zohar and Goldberg, [USENIX Security 2015](https://www.usenix.org/conference/usenixsecurity15/technical-sessions/presentation/heilman) | Eclipse attacks exploit control of a victim's peer connections and address information. | Parallel sockets, bounded buffers and correct consensus validation alone do not establish honest information sources or partition resistance. |

These comparisons inform the boundaries and omitted features. They are not evidence that CupidCoin inherits Bitcoin Core's operational maturity or the security properties of a protocol it has not implemented.

## Configuration and resource accounting

`RunOptions` owns up to one listener per normalized address family and 64 distinct numeric unicast destinations. At least one endpoint is required. IPv6 listeners remain explicitly `IPV6_V6ONLY`. All requested listeners must bind before the readiness callback, accepted connections or outbound dials. A later bind failure releases earlier listeners. CLI option validation precedes Node and socket creation; a bind failure occurs later and can follow opening the data directory.

| Policy | Default or bound |
| --- | --- |
| Inbound connections | 16 admitted sessions |
| Concurrent outbound passes | 2, capped by the configured destination count |
| Aggregate retained/reserved frame allowance | 16,777,216 bytes |
| Per-peer transport turn | 65,536 combined bytes, 16 native I/O attempts, one completed input-frame dispatch |
| New admissions per round | At most four accept attempts across the listeners and one outbound dial |
| Connection timing | Five-second connect cap, five-second byte-progress idle timeout, 60-second absolute lifetime |
| One outbound pass | 256 unknown-body requests, 134,217,728 charged frame bytes, 30 seconds across all pages and connections |
| Scheduling after completion | 30-second refresh after a reported peer tip; 250 milliseconds after a block/byte/time limit |
| Scheduling after a recoverable error | Exponential retry from one second to a checked 60-second cap |

For an effective outbound-slot count `k`, each slot reserves

```
S = 2 * 29 + MAX_BLOCK_BYTES + 4 + MAX_LOCATORS * HASH_BYTES
  = 4,198,206 bytes.
```

The inbound partition is `max_buffer_bytes - k*S`; a configured listener requires at least another 58 bytes. Multiplication, subtraction and deadline arithmetic are checked before sockets are opened. Slots do not borrow each other's entitlements. Thus inbound saturation cannot consume the memory reserved for an admitted outbound response. With two slots and the default aggregate allowance, 8,380,804 bytes remain for inbound frames.

A validated header page is copied into bounded metadata and its raw frame released before body requests. A slot reserves the maximum body response before sending `GETBLOCK`. Retained payload arrays have exactly the admitted size. Bounded session/page/locator metadata, allocator overhead, kernel socket buffers, CLI records and temporary objects during one synchronous dispatch remain separate costs. The resident ledger, history, index and deep-reorganization recovery are also outside this allowance. The formula is not a process-memory bound.

Memory credit and operation charging have different purposes. The pass counter charges outgoing frames, received headers and valid advertised payload lengths. An admitted partial payload retains its full operation charge even if the connection subsequently fails. A malformed type or length is rejected before payload charging. The counter describes reserved protocol work, not measured wire traffic. Repeated passes can run indefinitely, so per-pass limits do not establish a sustained bandwidth budget.

## Scheduling and accepted progress

The owner consumes a stable poll result before closing peer descriptors, admitting replacements or starting the next page connection. Marking a session finished retains its descriptor until that cleanup boundary. Rotating peer turns and listener admission prevent a fixed array position from winning every round. A full inbound cap removes listener interest from polling while outbound slots retain their separate entitlement.

Only a positive byte transfer renews an idle deadline. Readiness, `EINTR` and `EAGAIN` do not. The pass deadline includes connection establishment, scheduling waits and every page. A synchronous validation or storage unit is allowed to finish; the driver checks its stop/deadline state at the next boundary.

Each configured peer retains only its last validated accepted-or-known header as a cursor, alongside active-chain/genesis fallbacks for a new pass. Header-only information never becomes accepted progress. An unrelated peer's latest arrival cannot replace this cursor. If the remote branch changes during a single-anchor continuation, that pass may fail; a later pass starts with the fallbacks. The one-shot API retains its earlier global-arrival hint for compatibility.

If another session accepts a header while a requested body is arriving, the response still goes through `Node::accept_block`. This preserves known-header/different-body rejection. Only a successful `added` result increments new blocks, while the original body request and frame charge are counted once. Inbound sessions retain the exact page they offered; a later local reorganization does not silently substitute different offered bodies.

No borrowed coin, SQL statement, SQLite transaction, ChainUpdate reference or block reference crosses a poll wait. Completed block, transaction and body-read units return to owned protocol state. A recoverable peer outcome carries either `SyncResult` or the original `exception_ptr`; a failed pass does not receive a fabricated success result. Local storage errors do not become peer misconduct scores. An unavailable Node, allocation failure or callback exception stops the owner.

Node's durable publication rules remain observable. A block can be durable and coherently published before a later pending-file write reports an error. The runtime neither rolls that state back nor claims atomicity across those files.

## Shutdown and bounded CLI reporting

`RunControl` owns a nonblocking wake pipe with one consumer. Cross-thread writers request stop without touching Node. Reading one notification sets a sticky owner flag; the owner does not drain a pipe that another writer could keep filling. An already requested stop performs no socket work. A quiet poll watches the wake reader, closing the check-before-wait race.

The CLI installs SIGINT/SIGTERM handlers while the relevant signals are blocked and restores the previous handlers before destroying the wake descriptor. The handler preserves `errno` and performs only the wake write and its `EINTR` retry. A full pipe already represents a pending notification. These rules follow the documented [async-signal-safe operations](https://man7.org/linux/man-pages/man7/signal-safety.7.html). A future multithreaded CLI must coordinate signal delivery across its threads; this mask sequence is not a process-wide threading design.

After observing stop, the owner finishes any executing Node unit, propagates an unreported retained Node error, and can report already completed outcomes without scheduling another retry. Partial passes close without a successful outcome. A successful block acceptance followed immediately by stop need not send `DONE` or report a completed pass. This distinction prevents shutdown from hiding a storage failure or inventing protocol completion.

The ready and pass callbacks run synchronously on the owner with no live SQL scope. They must return promptly and may request stop; they cannot reenter Node or networking. Arbitrary application callbacks retain that contract. The CLI enforces a separate finite reporting policy so an unread pipe or socket does not stall peer scheduling or signal handling:

- Each output stream keeps at most one 4,096-byte record and a partial-write offset. Each emission makes at most eight write attempts. New whole records can be omitted while a prior record remains pending; a saturating counter is reported later when capacity allows.
- Socket output uses per-call `MSG_DONTWAIT` and `MSG_NOSIGNAL`. These flags do not change a shared open-file-description's status flags; see [`send(2)`](https://man7.org/linux/man-pages/man2/send.2.html).
- A FIFO or direct devpts slave is reopened through `/proc/self/fd` with a separate nonblocking description, checked against the original object. An owned duplicate is moved above descriptors 0–2 before another stream is inspected. Reopening can require permissions distinct from using an inherited descriptor; a setup failure is reported before Node construction. See [`open(2)`](https://man7.org/linux/man-pages/man2/open.2.html) and [`proc_pid_fd(5)`](https://man7.org/linux/man-pages/man5/proc_pid_fd.5.html).
- The devpts `ptmx` device is rejected rather than reopened, because opening it allocates a different terminal. Other arbitrary devices are not reopened. See the kernel's [devpts documentation](https://docs.kernel.org/filesystems/devpts.html).
- Initially closed/read-only streams and permanent output errors disable that stream. A FIFO with no reader may fail reopening with `ENXIO`; a subsequently closed pipe can produce `EPIPE`. SIGPIPE handling prevents output failure from terminating Node cleanup; see [`fifo(7)`](https://man7.org/linux/man-pages/man7/fifo.7.html).
- Regular files preserve the inherited offset and append semantics. Filesystem and arbitrary-device stalls remain operating-system limits. Shutdown performs no unbounded drain and can discard an incomplete status record. This is best-effort telemetry, not a durable event log.

The runtime's ready record follows successful binding of every requested listener. The older `serve` startup banner remains a request description printed before its bind attempt. The data-directory lock still excludes another stateful CLI command while `run` owns Node; wallet-only operations have their separate lock and path.

## Validation status

The original feature is `a896585efc5bf6f1330737927f18eb02e4ad5ecf`; integration with the merged sparse-branch work is `ca93c0e6b89b0bf5c6c8356b6625b5675dfd2166`. Compile-only checks preceded the frozen focused gate. They are not runtime or sanitizer results.

Two distinct controls were executed. The previous CLI rejected `run` as an unknown command, establishing only missing capability. A serialized driver bound a real ingress listener, required the peer's TCP-connect barrier, then blocked on one partial outbound response; it failed the intended independent-progress assertion. That control establishes sensitivity to the serialized scheduling behavior, not production correctness.

At the first frozen combined revision, GCC Release and Clang ASan/UBSan each passed 9 of 11 affected suites. Both failed the new runtime suite at a fixture I/O deadline and the CLI suite at its undrained-output progress predicate. Both required namespace suites passed. The original logs, binaries, source hashes and Testing directories were preserved before adding failure-only diagnostics. No successful full-runtime gate is claimed by this initial record; subsequent executed evidence and any corrections belong in [validation.md](../validation.md).

The dedicated fixtures cover admitted partial responses alongside independent inbound and outbound progress, both address families, resource partitions, per-peer cursors, overlapping accepted bodies, reorganizations, actual SQLite ownership/failure boundaries and owner shutdown. Maximum-payload credit tests use deliberately invalid padded bodies followed by a valid retry; they do not establish acceptance or timing of a valid maximum-sized block. Allocation observations concern the fixture's ordinary C++ allocation hooks, not aligned allocation, provider/SQLite C allocations or RSS. An orderly reopen and process exit do not prove power-loss durability. Isolated network namespaces on one host do not establish Internet reachability or independent operators.

## Source archive

The archive records the exact downloaded byte streams; GitHub blob IDs and lengths are also retained in the local provenance record. The following hashes identify the cited implementation/proposal snapshots.

| Artifact | SHA-256 |
| --- | --- |
| Core `src/net.cpp` | `27a5697ca2065ed38cb6cfea2eb3f561c49cc39fb922708575ac571b134d3210` |
| Core `src/addrman.h` | `198cbe03201d36dd95398dcaa8b0ca7ec7dc52faaf37e3f08367f7a868a1ff44` |
| BIP 31 | `602e3eed6e9ace1c3ec47a564f0f11a24cd0dfe6154c33bf053fca207c32655f` |
| BIP 130 | `c6137bd02b9f6c45b0390fbba782314e77436a81fe1d8343c19c981789a57894` |
| BIP 155 | `acf8a589041612260ec073dd7d74e4842928cb78204c4a9c8656e1b0618cf174` |
| BIP 324 | `14de484a709946348effa8264991cf124a34ecdaf0a3f9d68a42313287625ad8` |

The runtime adds no self-connection nonce, persistent address database, seed resolver, independent outbound selection, peer identity authentication, automatic transaction relay, duplex gossip or local RPC. A configured self-destination can consume bounded resources; endpoint equality is not node identity. Public-network completion still requires those designs, sustained work/bandwidth policy, portable socket backends, multi-host adversarial testing and independent review. Launch, economics and genesis constraints remain unchanged.
