# Historical body requests

Issue [#164](https://github.com/cupidthecat/cupidcoin/issues/164) requires a
node to recover the exact body of an already validated block independently of
the active chain's header pages. A block may belong to an inactive branch, or
both peers may already know its header. Ordinary synchronization skips known
blocks and continues to restrict `GETBLOCK` to the preceding offered page.

## Wire extension

The version 2 greeting, network identifier, genesis and frame checksum remain
unchanged. After a successful `HELLO` exchange, a client may send one
`GET_BODY_BY_ID` request as the first request on a fresh connection.

| Type | Code | Payload |
| --- | ---: | --- |
| `GET_BODY_BY_ID` | 13 | Exactly 48 bytes: requested block ID |
| `BLOCK` | 3 | Existing canonical block encoding, within its existing size limit |
| `BODY_UNAVAILABLE` | 14 | Exactly 48 bytes: requested block ID |

The server checks its known block index. For a retained block, including
genesis or an inactive block, it reserves maximum body credit before reading
and returns a `BLOCK` frame. For an unknown ID or a checked omission it
returns `BODY_UNAVAILABLE` with the same ID. Storage errors use the existing
failure path. Once the
response is sent the connection closes; another request requires another
greeting. The extension cannot be used in the middle of a header page or block
offer. It does not change `GETBLOCK`, `OFFER_BLOCK` or their response rules.

Older version 2 servers reject the unrecognized request; this is a failed
exchange, not an availability assertion. Either version can still perform
ordinary header-page synchronization with the other. No new message is sent
during an ordinary sync or unsolicited relay.

## Local verification and limits

`fetch_historical_body` requires an independently validated local `ChainEntry`
for the requested ID. It snapshots its body checksum before connecting, and
checks the returned header ID and full canonical body checksum against that
local commitment. Frame checksums detect transfer corruption but do not
authenticate the peer or substitute for the local commitment. An unavailable
reply must echo the requested ID; it describes that peer's response, not proof
that the body is absent from every source.

The one-shot caller exclusively owns the `Node` and cannot overlap a running
peer runtime or a storage transaction. `SyncLimits` applies to the greeting,
request, and response, including every frame header and admitted payload.
Zero allowances stop before opening a connection. The operation uses one
outbound slot's memory allowance, admits at most one body and returns an owned
byte array of at most `MAX_BLOCK_BYTES`. While returning the result, that array can coexist
with the bounded frame payload. Idle and connection lifetime limits still
apply. The server uses the existing aggregate buffer credit, per-peer I/O
quantum, deadlines and inbound source limits.

A complete result with no body means the peer explicitly reported unavailability.
A limit stop carries no body and retains its frame charge. Unsupported requests,
wrong IDs, checksum mismatches, malformed or truncated frames and storage
failures throw errors. The fetch does not accept a block, update arrival order,
change the selected chain or publish recovered bytes.

## Recover a stopped node from peers

The [schema v5 layout](durable-block-metadata.md#separate-storage-in-schema-v5)
distinguishes a checked omission from a missing or damaged record.
`restore-peer` uses the one-shot
request to fill body omissions in a stopped v5 or v6 directory. Work on a copy of the
complete closed directory, as in the [archive recovery guide](verified-history-archive.md#restore-all-omitted-bodies).

```sh
cupidcoin-history restore-peer regtest ./node-copy 127.0.0.1:39444 '[::1]:39444'
cupidcoin --network regtest --datadir ./node-copy verify
```

Use explicit numeric endpoints serving the selected network. The command
reads the checked omission records under the directory lock and releases
that snapshot before contacting peers. It tries the endpoints in order for
each body and accepts the exact bytes committed by the locally stored
identity. The shared allowances default to 256 body requests, 128 MiB of
charged frame bytes, and 30 seconds of network time. Requests a peer
reports unavailable use the same allowance as successful requests. An
optional `--limits REQUESTS BYTES MILLISECONDS` goes before the endpoints.

Downloads go into a temporary local file before the restore transaction
begins. Staging uses at most the charged frame allowance and buffers one
body at a time, plus the bounded list of omitted identities. The restore
transaction rereads the staged bytes, checks the current local identities,
and fully validates the resulting history before committing. The process
reports how many omissions it filled and how many frame bytes were charged.
On retry, a directory with complete history verifies locally and reports
zero replacements and zero charged bytes.

Add `--reindex` immediately after the directory if the local derived state
also needs repair.

```sh
cupidcoin-history restore-peer regtest ./node-copy --reindex 127.0.0.1:39444 '[::1]:39444'
cupidcoin --network regtest --datadir ./node-copy verify
```

The initial snapshot checks the omission identities without relying on the
stored selected tip or undo data. Peer requests and staging use the same
allowances. The final transaction restores the exact bodies, replays the
complete local history, and rebuilds and verifies the derived state before
commit. The report adds `"reindexed":true`. The CLI fixture recovers a
malformed tip and cumulative-work record from an IPv6 peer and verifies
that the rebuilt store reproduces its original restart anchor. In a
separate rehearsal on a copy of the 14-block public testnet, an Ohio IPv4
peer supplied two omitted bodies in 6,516 charged bytes. Reindex repaired
the damaged tip and undo checksum. The copy reproduced the verified tip,
restart anchor and byte-for-byte history archive.

An unavailable peer, exhausted network allowance, or changed store can
prevent recovery from completing. Uncommitted staged bytes leave all
omissions in place. The write transaction reacquires the directory lock and
checks the current snapshot, so a concurrent repair cannot cause stale
bytes to overwrite an accepted body. [SQLite isolation](https://www.sqlite.org/isolation.html)

The CLI tests use IPv4 and IPv6 peers and exercise budget stops and fallback.
A separate archive repair commits during a failed peer handshake. Recovery
continues with another peer and then verifies the already repaired store.
On a fresh public testnet copy, the Ohio IPv4 peer restored arrivals 1 and
14 and reproduced the original tip, restart anchor, and export commitment.
The original seed supplied the same history through ordinary synchronization
and rejected the by-ID request. A current build serving a testnet copy over
IPv6 loopback replicated the recovery.

## Recover during peer operation

The [anchored runtime option](local-restart-anchor.md#running-with-omitted-bodies)
can continue serving retained bodies while a checked omission is outstanding.
When a winning fork needs a disconnected body or a body for reconstructing
schema v6 undo, the interrupted sync reports
its block ID and keeps the previous selected chain. With outbound routes
configured, `run` queues that ID for a separate historical request. It
tries the sync peer first when available and rotates among eligible routes
after failures. A peer that supplies the winning fork can lack the particular
body needed to disconnect the old branch.

Each recovery connection uses one outbound slot and a shared block download
lease. The runtime queues up to 64 distinct block IDs and assigns each
active request to one peer. A runtime with two or more slots reserves one
for ordinary peer work. With three slots, two archive peers can retrieve
different bodies while another peer synchronizes. Learned routes still
share their reporting prefix's outbound allowance.

Each connection has the configured sync block, frame byte and time
allowances. Frame bytes include greetings and requests. The runtime waits
at least 250 ms after a connection start or completed attempt before opening
another recovery connection. A negotiated session can continue with an
unassigned ID using its existing allowance. Failed attempts back off and
a job retires after twice the current route count. Future syncs can report
the omission again.

The node checks the response against its validated block ID and canonical
body checksum before writing the omitted row in an owned transaction. No
network I/O takes place during that transaction. The blocked sync resumes
from its last accepted block and validates the candidate again. If another
disconnected body is needed, recovery repeats with that ID. An inbound
offer that needs an omitted body can trigger recovery too. Its sender
retries the offer through the existing backoff.

The signed regtest runtime test restores two old-branch bodies needed for
undo replay. It also reconstructs competing-branch undo from a retained
body. The test covers an unavailable source, a changed body, an over-budget
reply and inbound serving during a stalled transfer. The CLI test reindexes
the restored schema v6 store and checks that it reopens normally at the same
tip.

A three-slot regtest fixture holds the first historical response while a
second peer returns a different required body. Ordinary synchronization
completes while both requests are active. A separate database reader sees
the second body committed while the first body is still omitted and the
old tip is selected. Once recovery finishes, the winning fork is retried
and checked against the expected ledger.
