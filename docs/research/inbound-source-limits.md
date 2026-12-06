# Inbound connection limits by source

`serve` and `run` apply the same admission rule on non-loopback listeners,
including wildcard binds. Let `P` be the configured inbound session limit.
One IPv4 /24 or IPv6 /48 can hold at most `clamp(floor(P / 2), 1, 8)`
concurrent sessions. Within that allowance, one source address can hold up to
four. With the default `P = 16`, the prefix and address limits are eight and
four. Loopback binds retain the existing global limits for local test setups.

Both listener families also share a rolling accept allowance, including
loopback. The default is 128 attempts per second; `run` accepts values from
1 through 1024 with `--max-accepts-per-second`. The owner keeps a fixed ring
of expiry times and consumes a slot before each accept syscall, including
transient failures. When all slots are occupied, listeners leave the poll set
until the earliest expiry. Current sessions, outbound work, and local RPC
retain their existing readiness and deadline handling.

The owner uses the source address returned by the kernel after accepting a
TCP connection. Source ports and claims made inside protocol messages do not
affect the count. It checks the live inbound list before constructing a
session, so a refused socket uses no frame reservation and does not evict an
existing peer. Each refusal still consumes one accept attempt. A completed,
closed, or expired session releases its slot during the existing cleanup pass.
This rule changes no wire bytes or consensus rules.

Bitcoin Core v30.0 uses richer information when deciding which established
inbound connection to evict, including keyed network groups, uptime and
relay behavior. Its address grouping can also use an AS map. CupidCoin's
short-lived request sessions use a fixed prefix admission rule with no
per-source state beyond the live session list. The two mechanisms address
different connection lifetimes. [Bitcoin Core eviction](https://github.com/bitcoin/bitcoin/blob/v30.0/src/node/eviction.cpp)
[Bitcoin Core network groups](https://github.com/bitcoin/bitcoin/blob/v30.0/src/netgroup.cpp)

Several users behind one NAT share the address allowance, and a source with
access to multiple prefixes can occupy slots in each. Prefixes can also share
upstream routing. The caps limit simultaneous occupancy and aggregate accept
attempts. A flood can exhaust the shared rate and delay new legitimate peers.
Bounding repeated validation work, selecting independent outbound peers, and
measuring the effect on shared addresses still require separate work.
[Heilman et al. (2015)](https://www.usenix.org/conference/usenixsecurity15/technical-sessions/presentation/heilman)
[Tran et al. (2021)](https://www.usenix.org/conference/usenixsecurity21/presentation/tran)

The native namespace fixtures use real IPv4 and IPv6 sockets. They hold
four live sessions from one address, verify that a new source port does not
bypass the address limit, fill a prefix across different addresses, and
complete a handshake from a different prefix. They then finish one exchange
and verify that the freed slot is available immediately.
