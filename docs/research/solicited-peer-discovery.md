# Solicited IPv4 and IPv6 peer discovery

`run --discover-port PORT` enables address requests and responses on either test profile. A node starts from at least one numeric bootstrap peer if it needs to discover outbound routes. An operator can announce one endpoint per address family with `--advertise ENDPOINT` and a non-loopback listener of that family. The advertised port must match the selected discovery port. Discovery stays disabled unless requested.

## Wire exchange

The operation uses an ordinary version-two `HELLO` exchange that binds the network and genesis. The request is message type 9 (`GETPEERS`) with an empty payload. The reply is message type 10 (`PEERS`) and has one count byte followed by at most eight 19-byte records. Each record has a family byte (`4` or `6`), 16 address bytes in network order and a two-byte little-endian port. IPv4 uses the first four address bytes and 12 zero padding bytes. IPv4-mapped IPv6 records are rejected as a second encoding of the same address. A wrong count, unknown family, nonzero padding or zero port rejects the whole reply. The maximum frame payload is 153 bytes. The responder handles one request and closes the connection.

This request is separate from synchronization and transaction relay. A version-two peer that lacks discovery rejects it in the usual failure frame. The requesting node can still synchronize with that peer, and it delays another discovery attempt for that endpoint. A valid reply supplies candidate addresses, with no authority over peer identity or chain selection. The receiver independently checks all headers, blocks and transactions on every route.

Bitcoin's [BIP 155](https://github.com/bitcoin/bips/blob/master/bip-0155.mediawiki) supports several address families through typed variable-length records. CupidCoin's fixed record covers the two families supported by its TCP runtime. [Bitcoin Core's address manager](https://github.com/bitcoin/bitcoin/blob/v30.0/src/addrman.cpp) separates learned entries from tried addresses and uses randomized buckets and source grouping. The limits below are a smaller policy for the current short-lived, paged transport.

## Admission and scheduling

The runtime automatically dials only addresses on the operator's selected port, which must be at least 1024. It excludes the IPv4 special-purpose registry, IPv4 multicast and reserved addresses, and IPv6 outside the global unicast range. It also excludes the IPv6 special-purpose blocks within that range, including the documentation and transition prefixes. These rules leave existing manually entered addresses available for private networks. Local routing, NAT and address ownership remain the operator's responsibility. An address that passes the filter has no guaranteed Internet route. [IANA IPv4 registry](https://www.iana.org/assignments/iana-ipv4-special-registry/iana-ipv4-special-registry.xhtml) [IANA IPv6 registry](https://www.iana.org/assignments/iana-ipv6-special-registry/iana-ipv6-special-registry.xhtml)

A destination prefix with a configured endpoint is reserved for its configured routes. Other prefixes can hold up to two learned endpoints, each from a different reporting prefix. This gives the node a fallback when the first advertised endpoint is unreachable or stops responding. An exact repeat keeps its original reporting prefix. A reporting prefix can introduce up to four live candidates. Groups are IPv4 /24 and IPv6 /48. Candidates use the ordinary outbound synchronization scheduler and share its slot budget. The table has up to 32 learned entries in addition to the configured peers. An inactive candidate expires after 30 minutes without a completed synchronization pass. A completed pass renews the deadline. An expired inactive slot can be reused.

Each node runs at most one discovery exchange at a time, with a five-second absolute deadline, at least five seconds between starts, and five minutes between starts to one endpoint. The scheduler first requires a completed synchronization pass with that endpoint. Failures in the optional exchange leave the peer's ordinary synchronization state intact. The response includes explicitly advertised local endpoints and may include addresses whose outbound synchronization was completed within the last 30 minutes. It rotates the starting point for that selection and offers at most one endpoint per prefix.

Only one learned route per reporting or destination prefix can hold an active
outbound slot. Synchronization, discovery, relay and historical recovery all
charge that slot. Other routes from either prefix can take a turn when the
active connection ends. Slots can remain idle when few prefixes are available.
The reporting prefix records where the address was learned. Operator identity
and route independence require separate evidence.

When configured routes exist and at least two outbound slots are available,
learned routes can occupy at most one fewer than the slot limit. The
remaining capacity stays available for a configured route between attempts.
A single-slot runtime schedules the eligible routes in order. Bitcoin Core
also separates outbound connection classes and prioritizes saved
block-relay anchors in its [connection scheduler](https://github.com/bitcoin/bitcoin/blob/master/src/net.cpp).

`--remember-peers` saves only completed passes to configured destinations, including endpoints restored from that operator-owned cache. A completed pass establishes that a compatible peer reported a chain view the node could validate. An empty pass may carry no new blocks. Prefix diversity limits concentration within the chosen ranges. Independent operators, independently routed networks, malicious multi-prefix sources and the availability of bootstrap addresses require separate evaluation.

## Restart cache

With `--remember-discovered-peers`, a node saves learned endpoints that complete synchronization in a separate file named `learned-peers.dat`. The file uses its own versioned magic and SHA3-384 checksum domain. Its header binds the network identifier, genesis hash and selected discovery port. A count byte precedes up to 32 records, each with the 19-byte endpoint, the seven-byte reporting group and an eight-byte little-endian local Unix timestamp for the completed pass. The reporting group is a family byte followed by an IPv4 /24 or IPv6 /48, zero padded for IPv4. Records are stored oldest first. The largest valid file occupies 1,199 bytes.

On restart the node checks the entire file, including endpoint policy, network identity, duplicate target prefixes, per-reporter limits and timestamp ordering. Observations dated in the future or at least 24 hours old are skipped. Each remaining candidate enters the ordinary learned table with a monotonic lifetime of at most 30 minutes and at most its remaining wall-clock age allowance. Configured endpoints retain priority within their prefix. A cached route can bootstrap a restart, but it must complete a fresh synchronization pass before supplying addresses or receiving transaction relay. A restart by itself leaves the saved verification time unchanged. [Linux clock semantics](https://man7.org/linux/man-pages/man2/clock_gettime.2.html).

The first completed pass writes the file. Subsequent passes for the same route and reporting group are coalesced for five minutes. A new observation replaces the previous entry for its target prefix. If its reporting prefix is full, it displaces that group's oldest entry. At total capacity, it displaces the oldest retained entry. Old observations can survive temporary connection failures until their age limit. Bitcoin Core keeps separate new and tried tables with keyed buckets and more detailed reachability history. CupidCoin uses the smaller address set and retained provenance of its current transport. [Bitcoin Core address manager](https://github.com/bitcoin/bitcoin/blob/v30.0/src/addrman.cpp).

The node holds its existing data-directory lock and accepts only a private regular file owned by the effective user, without symlinks or additional hard links. Publication uses a new private temporary file, file synchronization, rename and directory synchronization. A failed acknowledgement after rename may leave either generation durable. The node stops using the optional cache for that run and preserves any file that can be inspected. Configured and live in-memory routes remain available. A cache-only startup with no usable route reports that it has no eligible peer. The checksum detects accidental damage. It cannot authenticate a snapshot against a writer with access to the data directory. Disk operations are synchronous and can delay the owner thread. [Linux `fsync`](https://man7.org/linux/man-pages/man2/fsync.2.html).

## Validation

The native runtime fixtures use a network namespace without an uplink. On both test profiles, a node starts with one configured bootstrap endpoint and discovers an IPv4 and an IPv6 peer. After the bootstrap shuts down, the IPv4 peer extends its chain, and the joining node imports and verifies the new block over the learned route. A scripted reporter also offers out-of-policy addresses and ports, repeated target prefixes and more than four eligible candidates. Only the four allowed attempts reach the connection path. Separate cases cover malformed address encodings, legacy rejection, explicit advertisement and a mismatched genesis. The commands and fixture setup are in the repository CI workflow and `tests/runtime_namespace_tests.py`.

Separate local CLI runs repeated the bootstrap shutdown on both profiles using four processes with separate node directories. After checking that the learned IPv4 route supplied the new block, each run compared the selected tip with the source and ran `verify`. The joining node's `peers.dat` contained exactly one record, the configured bootstrap address. The two learned destinations remained in memory for that process. A regtest run also queried the new tip through `rpc-info` while the discovery-enabled node was still running. These runs used isolated namespaces on one host.

The restart fixture closes and reopens the joining node with learned persistence on both profiles. It starts the second owner with an empty configured peer list and keeps the original bootstrap offline. A saved IPv4 route supplies a newly mined test block. Separate CLI processes reproduced that restart on both profiles and verified that the original configured-peer file remained separate. The cache tests exercise both address families, time boundaries, scope changes, prefix quotas, corruption, rename failure and a failed directory sync after rename. The runtime tests also verify that a malformed cache produces a warning while a configured listener still starts.

The reporting-group fixtures reopen with no configured routes, two outbound
slots and three cached destinations. The two earliest records come from
one reporting prefix and point to silent listeners. The third comes from
a different prefix and supplies a valid block before the stalled
connection times out. The tests repeat with IPv4 and IPv6 in each role
and verify the accepted ledger through a separate database connection.
Linking the same fixture against the previous runtime at `0ad3005` fails
the IPv4-stall case at the fixture's five-second I/O deadline.

The destination-prefix fixtures start with one cached route that accepts TCP
and stays silent. A second reporting prefix returns two addresses in its reply,
including a repeat of the silent route and a working alternate in the same
destination prefix. The tests leave a slot free during the stall, then close
the silent socket and verify that the alternate supplies a block. The cache
keeps the alternate with its actual reporting prefix. Both address families
use the same fixture in an isolated namespace.
