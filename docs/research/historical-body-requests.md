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
and returns a `BLOCK` frame. For an unknown ID it returns `BODY_UNAVAILABLE`
with the same ID. Storage errors use the existing failure path. Once the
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

## Remaining recovery work

The [schema v5 layout](durable-block-metadata.md#separate-storage-in-schema-v5)
distinguishes a checked omission from a missing or damaged record. Startup
still requires the complete body set. A stopped node can use
[offline repair](verified-history-archive.md#repair-one-stored-body) when
the record and its metadata are intact. A commitment-bound archive can
[restore several omissions together](verified-history-archive.md#restore-all-omitted-bodies).
Both operations validate the replacements and the complete local history
before committing.

The one-shot request returns candidate bytes to its caller. Runtime recovery
still needs the shared block-download lease and outbound slot accounting used
by synchronization, along with a path to recover missing parent state.
