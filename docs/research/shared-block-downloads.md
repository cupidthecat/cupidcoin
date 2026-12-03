# Shared block downloads

December 2, 2026. Tracking: [#77](https://github.com/cupidthecat/cupidcoin/issues/77), part of [#4](https://github.com/cupidthecat/cupidcoin/issues/4).

## Source comparison

Bitcoin Core revision [`0bc1e88dd332476e143eaee3c74911f4ce91f0a1`](https://github.com/bitcoin/bitcoin/tree/0bc1e88dd332476e143eaee3c74911f4ce91f0a1) tracks block requests across peers in [`src/net_processing.cpp`](https://github.com/bitcoin/bitcoin/blob/0bc1e88dd332476e143eaee3c74911f4ce91f0a1/src/net_processing.cpp). `FindNextBlocksToDownload` skips blocks already present or in flight. `BlockRequested`, `RemoveBlockRequest` and `FinalizeNode` maintain request ownership and release a departing peer's entries. Compact-block paths permit separately bounded redundant requests; this is not a universal prohibition on duplicate network traffic.

CupidCoin's existing sessions checked only the accepted chain before sending `GETBLOCK`. Two sessions could therefore request the same unknown body before either accepted it. The runtime already has one Node owner and a fixed number of outbound slots, so request ownership belongs to that owner. A shared table avoids duplicate work without adding a thread, a peer message, or a consensus rule.

## Ownership and failure

The runtime owns a fixed table with capacity for 64 hashes. Its usable entries equal the effective outbound slot count, and each session holds at most one claim. No block body, chain entry or database view is retained by the table. A claim means that a request is active; it is never evidence that a header or body is valid.

A session first skips accepted bodies, then tries to claim its next unknown hash. It charges the body request and reserves response memory only after successful acquisition. An unsuccessful acquisition retains no claim and consumes neither of those allowances. The slot's existing aggregate frame entitlement remains reserved for it.

A waiting session keeps its checked header page and original operation, idle and lifetime deadlines. Its socket is omitted from polling while another session owns the body, avoiding a loop on unsolicited readable bytes. The runtime retries it when ownership is released. A release after the waiter's maintenance turn makes its next deadline immediately due, so progress does not depend on unrelated socket activity. Waiting can itself expire; accepted progress remains available to later passes.

Ownership ends after Node accepts the response, after a recoverable failure or limit stop, or when the session is destroyed. The failure path releases the claim before consulting potentially unavailable Node state. RAII also releases it when an allocation or other fatal exception unwinds the runtime. The table outlives all sessions.

When another owner action has accepted the same header while a response is outstanding, the session still gives the complete response to `Node::accept_block`. A changed canonical body must fail even if the header is known. One-shot synchronization retains its existing behavior and has no shared registry.

## Bounds and tradeoffs

The table performs at most 64 comparisons per membership check and stores at most one hash per effective outbound slot. Each session retains at most one outstanding body request. The new wait state allocates no body and does not extend existing time allowances. These bounds do not cover total process memory, retained history, signature-validation time or disk latency.

Different hashes can download concurrently. Each session still validates and requests its own page in order; this is not a scheduler that distributes successive blocks of one chain across peers. A slow owner can delay other peers offering the same hash until its existing deadline or failure releases the request. If a separate inbound operation accepts that block meanwhile, waiters still defer until the outbound owner releases it. Repeated failed owners can still waste bandwidth over time. Node-wide bandwidth/work limits, public discovery, peer diversity, adaptive request reassignment and sustained multi-host testing remain separate work.

## Validation

The dedicated `network_download` suite uses scripted loopback peers and an observer on the Node owner thread. One peer withholds its body until a competing page has been processed. The tests check one request for the shared body, exact charged bytes, a one-block allowance preserved for a later unique body, disconnect and invalid-body failover, unrelated-peer progress, shutdown and a fresh runtime, deadline failover, one-shot synchronization and claim cleanup during exception unwinding. The deadline fixture visits the waiter before the owner, exercising a release later in the same maintenance pass. Waiting sockets must be absent from polling while their deadlines remain in the future.

Existing runtime regressions retain two separate guarantees. An owner-thread receive hook makes a canonical body known before decoding an outstanding response, checking both the legitimate duplicate and a changed body. The maximum-frame-credit fixture uses distinct sibling hashes to retain simultaneous pressure on two slots. Existing storage-poisoning, allocation-failure and shutdown/error cases also exercise live claims.

Local builds used GCC 13.3 Release and Clang 18.1.3 Debug with ASan, UBSan and leak detection, pinned OpenSSL 3.5.10 and SQLite 3.54.1, on x86-64 WSL. All 35 configured CTest entries passed across the focused networking runs and the remaining core runs. The ten networking entries included required IPv4/IPv6 namespace checks with `CUPID_REQUIRE_NETNS=1`; none skipped. The remaining 25 entries passed in 27.99 seconds with GCC and 55.13 seconds with Clang. Optional independent ML-DSA interoperability, benchmarks and fuzz targets were disabled in these local configurations; hosted CI enables those separately.

The first GCC run of the waiter-first fixture failed its observation check. Its fixed-array `poll` call had been fortified into glibc's `__poll_chk`, bypassing the original test hook; both header exchanges had completed before the owner deadline, but the observer recorded zero polls. A glibc-only wrapper now delegates to the real checked function and applies the same observation. The production implementation and assertions were unchanged. The final focused reruns passed in 3.03 seconds with GCC and 3.11 seconds with Clang.

A negative control compiled `src/network_runtime.cpp` from baseline `3c70cb07017e3c7645e37baa4f1cfda6f3b44e35` against the current headers and linked that object in place of the current runtime. The remaining library and new regression executable were the same. This selects the earlier independent-request behavior because that runtime supplies no shared registry. The first fixture failed with exit 1: `peer requests exactly the expected block body`. The old runtime requested the already claimed first block from the waiter, which expected the later unique block. To reproduce, use the compile options and includes in `CMakeFiles/cupid_core.dir/flags.make`, then insert the baseline object before `libcupid_core.a` in the new test's CMake link command.

Two additional internal code reviews found no blocking ownership, lifetime or validation issue. They are engineering reviews, not independent professional security audits. The updated 29-page whitepaper compiled without layout or reference warnings and was rendered for visual review.
