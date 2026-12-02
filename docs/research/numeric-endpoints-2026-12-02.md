# Numeric IPv4 and IPv6 peer endpoints

Recorded: December 2, 2026. [Issue #36](https://github.com/cupidthecat/cupidcoin/issues/36) replaces the transport's hardcoded IPv4 loopback address with an explicit numeric endpoint. This is one step under the public-network work in [#4](https://github.com/cupidthecat/cupidcoin/issues/4). The network identity, wire version, consensus rules and block-validation path remain unchanged.

## Address identity and input rules

`PeerEndpoint` owns an address family, four or sixteen network-order address bytes, and a nonzero host-order port. Native socket structures stay inside the transport implementation. Equality compares normalized binary values; it does not depend on an operating system's preferred IPv6 text spelling.

The parser accepts `IPv4:PORT` and `[IPv6]:PORT`. The CLI also accepts a bare decimal port, preserving the existing `127.0.0.1` behavior. Ports must be in 1..65535; leading zeroes in a port remain decimal. IPv4 requires four decimal octets without ambiguous leading zeroes, including a dotted tail inside an IPv6 literal. Abbreviated, hexadecimal and octal IPv4 spellings are rejected. Hostnames, service names, URLs, CIDR suffixes, whitespace, NUL bytes and trailing data are rejected before conversion. The bounded host copy goes to `inet_pton`; no resolver, DNS request or family fallback is involved.

Only the IPv4-mapped IPv6 prefix `::ffff:0:0/96` is normalized to IPv4: eighty zero bits, sixteen one bits, then the IPv4 address. Normalization occurs before classification, equality and socket selection. Other embedded-IPv4 IPv6 forms keep their IPv6 identity. This avoids treating every address containing a dotted tail as an IPv4 peer. RFC 4291 defines the distinct address forms; RFC 5952 explains why text aliases should not define internal identity.

Output uses dotted IPv4 or bracketed IPv6 followed by the decimal port. IPv6 formatting comes from `inet_ntop` on the supported platform. Linux formatting checks do not establish an identical presentation on every future platform; the binary value is the authoritative identity.

## Bind policy and peer policy

| Address or form | Listener behavior | Outbound peer behavior |
| --- | --- | --- |
| Bare CLI port | Bind `127.0.0.1` | Connect to `127.0.0.1` |
| Explicit IPv4 loopback or `::1` | Admit loopback peers of that family | Connect to that endpoint |
| Explicit non-loopback unicast | Admit supported unicast peers of that family | Make the requested numeric connection |
| `0.0.0.0` or `::` | Bind only the named address family | Reject before node or transaction-file access |
| IPv4-mapped IPv6 | Normalize and use IPv4 | Normalize and use IPv4 |
| Multicast or IPv4 limited broadcast | Reject | Reject |
| IPv6 link-local address, zone suffix or nonzero native scope ID | Reject as unsupported | Reject as unsupported |

An explicit non-loopback address is the operator's opt-in; no second remote-access flag is required. Manually selected private, shared, unique-local and documentation unicast addresses are allowed. This is a reachability interface, not a policy for advertising public addresses. A future address manager must separately classify addresses for gossip, selection and diversity.

IPv6 listeners set `IPV6_V6ONLY=1` before bind and treat failure as an error. Linux and Windows have different documented dual-stack defaults, so relying on the default would change a listener's admitted families across platforms. A mapped literal selects an IPv4 listener after normalization; a wildcard IPv6 listener does not silently acquire an IPv4 binding. Coordinating several listeners through one node owner remains separate work.

Scoped IPv6 support is deliberately absent. A zone is meaningful in a local routing context, so stripping it could select a different destination. RFC 9844, published in August 2025, updates scoped-address user-interface guidance and obsoletes RFC 6874. Later support must preserve an interface or scope explicitly through parsing, configuration and native conversion. This change neither interprets percent-encoded zones nor accepts a scope and discards it.

## Native boundaries, scheduling and errors

Accepted sockets enter RAII ownership before peer-address decoding. Each accept begins with a fresh `sockaddr_storage` and length. The decoder checks the reported length and family before copying into an aligned family-specific structure, requires the exact native size, rejects unsupported scope/address values, and returns an owned endpoint. Admission checks both the reported family and normalized family. An address rejected after accept still consumes the existing finite connection count and accept-round budget.

Linux can return a pending connection's network failure from `accept4`. Those documented per-connection errors consume one bounded accept attempt before retry; listener failures and descriptor or memory exhaustion remain errors. The existing scheduler still owns node operations serially, rotates peers, limits per-round work, reserves frame memory and enforces idle and lifetime deadlines. Address handling introduces neither a second response queue nor concurrent access to Node.

Client connections use the selected family, nonblocking connect, readiness polling and `SO_ERROR`. The five-second connect cap is limited further by the operation-wide synchronization deadline. Refused loopback connections retain the short startup retry used by local commands and tests. A refused non-loopback connection is reported after that attempt; retry scheduling for remote peers belongs to the future peer manager. Accepted blocks still survive a later synchronization limit or restart.

Transport-owned socket, timeout and EOF errors identify the normalized endpoint. Synchronous Channel and Server objects borrow their caller's endpoint only for the operation's lifetime. The implementation does not wrap consensus or storage exceptions to add that context; wire-validation errors and normal synchronization-limit results retain their original classification.

The CLI validates arity, endpoint purpose and synchronization limits before constructing Node. Relay validates its endpoint before reading or decoding the transaction file. Synchronization keeps its existing JSON fields and relay keeps its verified transaction-identifier output. The listener's startup text names the normalized requested endpoint; it precedes bind and is not proof that a socket is listening.

## Reference implementation comparison

The review used Bitcoin Core 32.1 at commit `f0de87f040621468b956f01f526a43a010310501`. The annotated `v32.1` tag resolves through tag object `94f59fa45ea443882655625f4a647608274453e2` to that commit. `CNetAddr::SetLegacyIPv6` normalizes the mapped prefix, `CService::SetSockAddr` checks native lengths, and the lookup layer rejects embedded NUL and separates numeric lookup from name resolution. Bitcoin retains IPv6 scopes and supports several additional network types; CupidCoin currently rejects scopes and implements only these two IP families. CupidCoin uses `inet_pton` and explicit lexical checks rather than importing Bitcoin's resolver and proxy architecture.

The source files were retrieved through the GitHub contents API at that commit and inspected without executing them. SHA-256 of the decoded source bytes:

| Source | SHA-256 |
| --- | --- |
| `src/netaddress.cpp` | `d8714d78569b92e8ce49b8cf845f8e3008ed739e20e44b025526e0ef92ae7c34` |
| `src/netbase.cpp` | `8ce65970f8695746888a42bead3f0f9129119e3bc5774593bf5896690e57f848` |

## Validation boundaries and remaining network work

Source `5aa9eab31ee377305b205b62cfd1bcabe98bdd03` passed the first focused eight-suite gate under GCC 13.3 Release and Clang 18.1.3 Debug with ASan/UBSan and leak detection. The new suites reported 271 endpoint checks, 137 CLI checks and 44 namespace checks in each configuration; all 74 frozen source/data hashes stayed unchanged. Existing port-only, node, storage, CLI and scheduler regressions also passed. The [validation record](../validation.md#numeric-ipv4-and-ipv6-endpoints-december-2-2026) records the exact configurations, source revisions and integration results.

The C++ synchronization fixtures transfer three coinbase-only blocks, stop after one, reopen and resume to the exact source state, then relay a real ML-DSA-signed payment. Other cases check independently assembled wire frames, incomplete and coalesced requests, malformed greetings, truncated replies, rejected native records and exact descriptor cleanup. One-host namespace cases use actual nodes on isolated non-loopback IPv4 and IPv6 addresses, wildcard listeners and loopback/family isolation. Local gates require namespace coverage; a missing capability fails those gates, and a failure after setup is never a skip. CTest's ordinary invocation can report an explicit capability skip on unsupported hosts.

The preserved previous executable fails the same IPv6 CLI capability test with an unsigned-integer parsing error. Its recorded output identifies missing endpoint syntax. Child action-local nodes and sockets are destroyed before `_exit`; that exit omits a separate child LeakSanitizer exit sweep. Parent leak checking remains enabled. These limits are retained alongside the passing assertions.

These checks exercise the node and native sockets on one Linux host. They cannot establish external routing, NAT behavior, firewall configuration, Internet availability, Windows/macOS behavior, sustained load or independent operators. Only the existing regtest network is enabled. Public testnet parameters, bootstrap infrastructure, persistent address management, independent outbound selection, automatic propagation, encrypted transport, Tor/proxy support and multi-host adversarial testing remain outstanding. Numeric public-address support alone does not establish decentralization or eclipse resistance.

## Primary references

- IETF, [RFC 4291: IP Version 6 Addressing Architecture](https://www.rfc-editor.org/rfc/rfc4291.html), especially unspecified, loopback, mapped and link-local addresses.
- IETF, [RFC 5952: A Recommendation for IPv6 Address Text Representation](https://www.rfc-editor.org/rfc/rfc5952.html), representation aliases and the distinction between text and internal storage.
- IETF, [RFC 9844: Entering IPv6 Zone Identifiers in User Interfaces](https://www.rfc-editor.org/rfc/rfc9844.html), August 2025; obsoletes RFC 6874.
- Linux man-pages, [`inet_pton`](https://man7.org/linux/man-pages/man3/inet_pton.3.html), [`IPV6_V6ONLY`](https://man7.org/linux/man-pages/man2/IPV6_V6ONLY.2const.html), and [`accept`](https://man7.org/linux/man-pages/man2/accept.2.html).
- Microsoft, [Dual-Stack Sockets](https://learn.microsoft.com/en-us/windows/win32/winsock/dual-stack-sockets), IPv6-only default and IPv4-mapped addresses. This is a portability reference, not evidence of a CupidCoin Windows implementation.
- Bitcoin Core, [32.1 release notes](https://bitcoincore.org/en/releases/32.1/), pinned [`netaddress.cpp`](https://github.com/bitcoin/bitcoin/blob/f0de87f040621468b956f01f526a43a010310501/src/netaddress.cpp) and [`netbase.cpp`](https://github.com/bitcoin/bitcoin/blob/f0de87f040621468b956f01f526a43a010310501/src/netbase.cpp). No upstream code was copied into this implementation.
