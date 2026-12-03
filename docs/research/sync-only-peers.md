# Explicit pull-only peers

Bitcoin Core maintains separate outbound block-relay connections to reduce
the topology information revealed by transaction and address traffic. Its
connection policy also distinguishes manually selected routes, address
fetches and outbound netgroups. See the [connection types](https://doxygen.bitcoincore.org/connection__types_8h.html)
and [peer connection scheduler](https://github.com/bitcoin/bitcoin/blob/master/src/net.cpp).
Those persistent connections and address-selection rules do not map directly
to CupidCoin's short-lived, paged synchronization sessions.

`run --sync-only ENDPOINT` adds an explicit numeric destination to the
ordinary bounded pull scheduler. It validates headers, proof of work and
blocks through the same path as `--connect`. A completed pass establishes a
local view of the remote chain, and subsequent passes can discover a more-work
branch even if normal transaction relay peers omit it. The route keeps its
restartable in-memory cursor, retry schedule and normal frame entitlement.

Pull-only destinations never receive outbound transaction offers, block
offers or address requests, even with `--announce-blocks` and
`--discover-port`. They are excluded from the outbound address response and
are not added to `peers.dat` or the learned-peer cache. Repeated synchronization
does not promote them into a full-relay role. The explicit endpoint must be
configured again at restart. If an endpoint was already in the configured
peer cache as a full-relay route, the explicit pull-only role takes precedence
for that run; the old cache entry is not rewritten. Keep the explicit role in
your service configuration or start without the old cache if it should remain
pull-only.

Each numeric endpoint may appear only once across `--connect` and
`--sync-only`, including IPv4-mapped aliases. They share the 64-destination
limit and the same outbound concurrency, frame and synchronization budgets.
An all-pull-only configuration does not reserve extra discovery slots unless
learned-cache operation is explicitly enabled. Other configured and learned
peers retain their existing roles. Inbound listeners remain independent;
the option is not an inbound access-control rule.

Select pull-only routes from independently administered and routed networks.
Different addresses, or different address families of one server, do not
establish independence. A peer still sees the source IP and block locator,
and a network observer may correlate connections. This feature does not
implement anonymous transport, randomized anchor selection, a protected
outbound slot or a complete eclipse-resistance policy.

## Validation

The runtime relay fixture uses a real source with a newer block and a scripted
peer at an older common anchor. With a locally admitted payment and discovery
and block offers enabled, both pull-only destinations continue synchronization.
The source receives no payment, the scripted peer receives only sync requests,
and the target verifies the imported chain after restart. CLI regressions
check an IPv6 pull-only route, durable progress, no full-relay cache admission,
duplicate aliases and validation before opening the data directory.

On WSL 2, GCC 13.3 Release and Clang 18.1 Debug with ASan, UBSan and leak
detection each passed the `network_runtime`, `network_relay`, `runtime_cli`
and `peer_cache` suites. These fixtures exercise real loopback TCP peers.
They do not establish independent public operators or WAN availability.
