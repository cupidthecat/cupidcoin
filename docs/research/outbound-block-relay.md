# Relay accepted blocks over an outbound connection

A node that accepts inbound TCP sessions can serve its selected chain to a
peer. A miner behind NAT needs another way to offer its blocks to a public
peer so that peer can serve them. BIP 130 describes the round trip that a
header-first announcement avoids. CupidCoin uses one short exchange on its
existing connection model. [BIP 130](https://github.com/bitcoin/bips/blob/master/bip-0130.mediawiki)

After the version-two greeting, type 11 carries one canonical block header.
The receiver can acknowledge a known identifier, send an empty type-12
deferral or request the identifier with the existing `GETBLOCK` frame. The
receiver defers when the parent is unknown or no request slot is available.
It uses contextual header and proof-of-work validation before requesting a
body. Invalid headers follow the usual failure path. The sender supplies at
most one solicited body and expects the same identifier in the acknowledgement.
An acknowledgement advertises the receiving peer's state. Other peers still
verify the block themselves.

One inbound offer can hold a body request at a time. It shares duplicate
detection with outbound synchronization and keeps separate claim capacity.
Body credit is reserved before emitting a request. Existing session deadlines,
framing, per-round I/O limits and the Node acceptance and persistence path
still apply. The sender opens no extra outbound slots. It retries failed
offers with backoff and leaves ordinary sync available to peers that reject
the optional message.

With `--announce-blocks`, each destination can learn the next locally active
block after its last reported or acknowledged position. A subsequent offer
can continue from there. For a known competing tip, the sender searches at
most 16 entries for an active ancestor. The receiver keeps no orphan body
queue. Older history and longer divergent branches continue to use locator
synchronization through reachable peers. This exchange provides one-hop
publication. Network-wide relay latency and recovery after loss of reachable
routes require longer tests across independent operators.
