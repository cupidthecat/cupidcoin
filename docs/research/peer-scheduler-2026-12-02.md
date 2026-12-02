# Bounded inbound peer scheduling

Recorded: December 2, 2026. [Issue #32](https://github.com/cupidthecat/cupidcoin/issues/32) replaces the synchronous inbound connection loop. This is local transport policy; wire version 2, consensus rules and the outbound synchronization budget retain their existing meaning. Public networking remains part of [#4](https://github.com/cupidthecat/cupidcoin/issues/4).

This record preserves the scheduler milestone's original scope. The later [numeric-endpoint change](numeric-endpoints-2026-12-02.md) adds explicit IPv4/IPv6 bind and connect addresses while retaining this scheduler. Discovery, peer selection and public-network validation remain open.

## Problem and decision

The previous server accepted one socket, completed its greeting and entire request exchange, then accepted the next socket. Its channel used nonblocking system calls internally, but waited on that same connection whenever progress stopped. A peer that completed the greeting and then sent only part of a request could therefore delay every later peer until the five-second idle timeout. Repeated byte progress could extend that delay up to the connection's lifetime limit.

The replacement has one `poll` loop owning every admitted peer. Each peer keeps framing offsets, an explicit protocol phase, deadlines, and at most one incoming and one outgoing payload. Ready peers receive bounded turns. All `Node` operations remain on this calling thread, and no database snapshot or borrowed chain reference survives a scheduling wait. SQLite's own [threading modes](https://www.sqlite.org/threadsafe.html) describe synchronization of database objects; they do not make CupidCoin's compound chain, database and pending-state transitions safe for concurrent callers.

A thread per connection would require a separate synchronization and ownership design for those transitions. This change instead fixes socket scheduling while preserving their existing serial execution. One transaction validation or body read can still delay other peers until that synchronous operation returns. The scheduler makes no hard latency or preemption guarantee.

## Resource and lifetime contract

Default policy admits 16 peers, reserves at most 16 MiB for retained frame storage, and accepts at most four new sockets per polling round. Each peer receives at most 65,536 combined read/write bytes, 16 native I/O attempts, and one complete request dispatch per round. The starting peer rotates. The listener is omitted from the poll set when peer slots or minimum frame credit are unavailable, so a full listener cannot force repeated immediate polls.

The frame allowance includes two fixed 29-byte headers per admitted peer and its reserved payload bytes. Retained payloads use exact-sized byte arrays; temporary encoding vectors and their spare capacity do not survive a dispatch. Payload reservations precede allocation. Known output obligations are reserved before node work: transaction acknowledgement bytes and their checksum are prepared before submission, and a block request reserves the maximum block payload before reading its body. Unused reservations shrink to the exact retained payload size. Finishing or closing a peer releases its payload credit; its socket and header credit remain until the current readiness snapshot has been consumed.

The allowance does not include bounded peer metadata, allocator overhead, kernel socket buffers, or one synchronous dispatch's temporary decoding, encoding and checksum data. It is not a process-RSS or whole-node memory bound. When a valid next payload or response cannot obtain credit, the connection closes; it does not wait indefinitely holding another peer's credit. A small configured allowance may therefore reject a block request even when the actual block would have fit, because its size is not stored in the in-memory index and the server reserves the maximum before reading it.

Inputs are paused while an output frame remains pending. There is no accumulating response queue behind that frame. Header magic, phase, type and message-specific length are checked before incoming payload storage is admitted. The existing 128-MiB per-connection frame allowance still applies. A connection serves one header page, including requests for its offered bodies, or one transaction submission.

Only positive byte transfers renew the five-second idle deadline. Readiness notifications, interrupted calls and `EAGAIN` do not count as progress. A separate 60-second absolute lifetime limits trickling traffic. Socket waits use the earliest deadline; a synchronous validation or storage operation already running can finish after it. The [`poll` specification](https://man7.org/linux/man-pages/man2/poll.2.html) also allows timer rounding and scheduling delay, and warns that readiness does not make an arbitrarily large write safe without nonblocking I/O.

`POLLHUP` can accompany buffered input, so `recv` determines whether a complete request or premature EOF remains. Closed peers are marked during processing, but their descriptors are not released until every event in that poll snapshot has been consumed. Replacements are accepted afterward. This prevents a recycled numeric descriptor from inheriting another connection's event. A finite `max_connections` counts all accepted sockets, including rejected ones; after that count the server drains admitted peers to completion or deadline.

## Research informing the design

| Primary disclosure | Relevant failure | Design consequence |
| --- | --- | --- |
| [CVE-2015-3641](https://bitcoincore.org/en/2024/07/03/disclose_receive_buffer_oom/), disclosed July 3, 2024; fixed in 2015 | Declared message sizes could force excessive receive-buffer allocation per peer. | Check type-specific lengths and aggregate credit before payload allocation. |
| [CVE-2024-52915](https://bitcoincore.org/en/2024/07/03/disclose-inv-buffer-blowup/), disclosed July 3, 2024; fixed in 2020 | One incoming inventory message could enqueue many responses that the sender refused to drain. | Bound outgoing storage as well as incoming storage, and dispatch only one request per peer turn. |
| [CVE-2026-117349](https://bitcoincore.org/en/2026/10/28/disclose-fpausesend-oom/), disclosed October 28, 2026 | Paused peers still accumulated announcements, and old protocol behavior bypassed their disconnection rule. | Pausing writes must not permit an unbounded secondary queue; lifetime limits must apply independently of optional protocol features. |
| [CVE-2026-117350](https://bitcoincore.org/en/2026/10/28/disclose-tcp-oom/), disclosed October 28, 2026 | Exceptional readiness in a non-Linux `select` backend bypassed paused-read policy. | Every event path must respect admission and backpressure. Native platform support requires backend-specific tests. |
| [CVE-2026-117348](https://bitcoincore.org/en/2026/11/20/disclose-orphan-inv-stall/), disclosed November 20, 2026 | Duplicate orphan announcements multiplied parent-search work within one message and stalled other peer processing. | A frame-count quantum alone does not bound dispatch cost. Future inventory and orphan processing need deduplication and explicit work limits. |

These are reported failures in Bitcoin Core, not claims that CupidCoin implements or reproduces the same affected paths. The table records the engineering lessons applied here or retained for later features. CupidCoin currently has no inventory relay or orphan pool.

## Validation and remaining work

The scheduling regression first completes peer A's greeting to prove that the server admitted it, then leaves its next request incomplete. Peer B must finish while A remains connected, within an allowance below the old idle timeout. The actual previous core library provides the negative control. Other cases exercise partial sends, `EAGAIN`, fragmented/coalesced frames, output stalls, credit release, invalid headers, fairness, absolute lifetime despite byte progress, finite draining and descriptor lifetime. Test-only syscall wrappers must not appear as activation paths in production source.

The admitted-peer isolation case fails against the actual previous core library and passes with the scheduler. All 15 suites pass under GCC Release and Clang with ASan/UBSan, including 369 scheduler checks and the existing synchronization, relay, storage-error and reorganization cases. Both builds pass the validation and body benchmark smokes. The [validation record](../validation.md#bounded-inbound-scheduling-december-2-2026) gives source pins, timings, exact controls and coverage limits. These finite local cases do not qualify public operation or establish a bound on total process memory.

This step retains manually selected IPv4 loopback endpoints. Numeric IPv4/IPv6 endpoints, public bind/connect policy, persistent address management, independent outbound selection, DNS seeds, multi-peer downloads, inventory relay, orphan handling, encrypted transport and sustained multi-host tests remain separate requirements. Peer diversity and eclipse resistance require those broader mechanisms; a connection cap and timeouts do not establish them. No public server or value-bearing network is activated by this change.
