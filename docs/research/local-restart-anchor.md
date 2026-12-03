# Locally authenticated restart anchors

Schema v3 authenticates branch state using persistent content-addressed trees. A root read from the database alone cannot establish that its contents represent a valid chain. The ordinary startup path therefore validates retained block bodies and compares their computed roots and undo records. This is also the default when no restart anchor is supplied.

## Operator-held commitment

After independently validating a local chain, an operator can retain a small commitment separately from the database. It covers the complete local block-arrival prefix, including accepted competing branches, not merely the selected chain. It is not a consensus field, a peer message, an externally endorsed checkpoint, or a mechanism for bootstrapping a new node without consensus validation.

With `H` denoting the existing SHA3-384 domain-separated hash encoding, the transcript starts with `H("CupidCoin/restart-prefix/start/v1", consensus_parameters || genesis_id)`. Each fixed-width record commits to the previous digest, block ID, canonical header, body digest, cumulative work, undo digest, undo item count (little-endian 64-bit), and authenticated state root, in arrival order, under `CupidCoin/restart-prefix/record/v1`. The final digest under `CupidCoin/restart-prefix/end/v1` binds the record count and selected tip. The token is the decimal number of non-genesis records, a colon, and the hexadecimal digest. See `RestartCommitment` in `src/chainstate.cpp` and the independently encoded Python transcript in `tests/restart_anchor_cli_tests.py` for the exact field encoding.

Use a stopped schema-v3 node's existing directory:

```sh
cupidcoin --datadir /path/to/node restart-anchor
# Retain the printed token independently of this database and its backups.
cupidcoin --datadir /path/to/node --restart-anchor "$ANCHOR" info
cupidcoin --datadir /path/to/node --restart-anchor "$ANCHOR" run
```

Use the same network arguments as for ordinary startup. The option is explicit; the node does not read an anchor from its own database or accept one from a peer. Never substitute a token supplied by an untrusted source. An existing valid anchor can authenticate an older prefix, after which startup fully validates the appended suffix. After verifying the resulting state, the operator can export a newer token. A malformed, mismatched or too-long prefix is rejected. Startup with no anchor retains ordinary validation; `verify` and `reindex` remain available for independent reconstruction. Do not use an older anchor to assert that a database contains every block accepted since that anchor was created.

## Restoration and remaining costs

The authenticated prefix is restored tentatively. SQLite incremental BLOB reads extract only the fixed header and undo count fields rather than allocating the entire historical payload. Header rules and cumulative work are checked. The complete ordered transcript must match before any retained root can be used to validate an appended block. Suffix records follow the ordinary consensus replay path. The selected tree is traversed with canonical encoding, content hash and prefix checks, and its complete ledger is compared with the materialized SQL state. The historical body and undo digests are retained for verified reads on demand.

Unread historical payloads can contain damage that is detected only when accessed or during explicit full verification. A valid anchor is not a backup of those payloads. Missing or corrupt selected nodes or an inconsistent selected ledger prevent startup. SQLite integrity checks, metadata scans, header checks, selected-tree traversal, SQL index checks and resident header/root/ledger state still incur costs that grow with retained history or live state. Incremental BLOB reads do not imply zero disk I/O. This path is not yet a bounded-memory storage architecture or a complete pruning design. It does not change the default storage format.

## Primary references

- [Bitcoin Core AssumeUTXO design](https://github.com/bitcoin/bitcoin/blob/master/doc/design/assumeutxo.md): distinguishes a snapshot assumption from completed historical verification. CupidCoin's local anchor instead relies on an operator's own previously validated history.
- [SQLite incremental BLOB handles](https://www.sqlite.org/c3ref/blob_open.html) and [incremental BLOB reads](https://www.sqlite.org/c3ref/blob_read.html): bounded field extraction from stored records.
- [SQLite isolation](https://www.sqlite.org/isolation.html), [WAL](https://www.sqlite.org/wal.html) and [integrity pragmas](https://www.sqlite.org/pragma.html): transaction ownership and integrity-check costs; these checks do not establish consensus validity.

The next storage work must bound the resident index and selected-state representation, define retention and recoverability for healthy historical roots, and benchmark signed histories, competing branches and interrupted recovery together. Production defaults require that evidence and independent review.
