# Persisting manually selected peers

December 2, 2026. Part of the networking work tracked in [#4](https://github.com/cupidthecat/cupidcoin/issues/4).

Bitcoin Core keeps untried and tried address tables on disk so a restarted node need not bootstrap from DNS each time. Its address manager combines source-group bucketing, randomized selection, success history and test-before-evict behavior to limit the influence of localized attackers. Heilman et al. demonstrated that a victim's persisted address table could be poisoned before restart, enabling eclipse attacks. A cache alone therefore cannot establish peer diversity.

Sources: [Bitcoin Core 32.1 address manager source](https://github.com/bitcoin/bitcoin/blob/f0de87f040621468b956f01f526a43a010310501/src/addrman.h), [Bitcoin Core Onboarding: Addrman](https://bitcoincore.academy/addrman.html), and [Heilman, Kendler, Zohar and Goldberg, USENIX Security 2015](https://www.usenix.org/conference/usenixsecurity15/technical-sessions/presentation/heilman). The [prior runtime research](peer-runtime-2026-12-02.md) records the SHA-256 digest of the pinned source. No Bitcoin code was copied.

## Decision

Regtest currently has no address-advertisement messages. `run --remember-peers` is an explicit opt-in to retain previously configured endpoints that complete synchronization. A pass ending at a block, byte or time limit, a failure, or an inbound connection cannot add an entry. A completed pass proves only that the peer supplied a chain view the node could validate. The peer may still withhold better work, be compromised, or belong to the same operator as other peers.

Keep at most 64 entries, normalize endpoints before comparison, and replace the oldest admission when a newly completed endpoint arrives at capacity. A repeat completion does not rewrite or refresh the entry. On startup explicit endpoints retain their order; append distinct cached endpoints until the runtime's 64-destination limit. Revalidate the combined configuration, including outbound frame credit, before opening sockets. With no explicit or saved destination and no listener the command fails. The flag does not affect one-shot sync, relay or serve. Omit the flag to ignore the cache, or remove the file while the node is stopped to reset it.

The cache is local, not a consensus object or wire message. Its file layout is:

| Field | Bytes |
| --- | ---: |
| `CUPPEER` and version 1 | 8 |
| Network identifier (little endian) | 4 |
| Genesis hash | 48 |
| Record count (0 through 64) | 1 |
| Each record: family (4 or 6), 16 address bytes, little-endian port | 19 |
| `tagged_hash("CupidCoin/peer-cache/v1", preceding bytes)` | 48 |

IPv4 records use four network-order address bytes and twelve zero padding bytes. IPv6 records use all sixteen bytes; mapped IPv4 must be encoded as IPv4. The largest valid file is 1,325 bytes. Reading rejects symlinks, nonregular files, oversized or changing lengths, unknown encodings, mismatched network/genesis, checksum errors, wildcard addresses and duplicates. It opens the path nonblocking to avoid waiting for a FIFO writer. Missing files are normal. Other read failures prevent startup and preserve the evidence.

The node's data-directory lock serializes access. A new entry is encoded and published with the existing private temporary file, file sync, rename and directory sync sequence. Only then is the in-memory list replaced. An error stops the CLI runtime; if rename succeeded before a later sync error, the new file may already exist and will be checked on restart. This is a local storage boundary and can delay the single runtime owner. The cache is not protected from an actor who can edit the data directory and recompute the checksum.

## Future public address management

A public address manager needs separate admission rules for advertisements, a source and destination diversity model, routability policy, bounded message and insertion work, randomized selection, stale-entry and collision policy, and independent bootstrap paths. Numeric prefix grouping alone cannot establish independent ownership. Persisted addresses must never be treated as authenticated identities, valid work, or permission to bypass consensus. Public discovery, DNS seeding, address gossip, diversity tests and sustained independent multi-host testing are outside this increment.

## Validation

On WSL x86-64, GCC 13.3 Release and Clang 18.1 Debug with ASan, UBSan and leak detection each passed all 33 configured CTest suites, including required isolated-network tests (`CUPID_REQUIRE_NETNS=1`). OpenSSL 3.5.10 and SQLite 3.54.1 were linked from the existing pinned dependency builds; the dependency libraries themselves were not sanitizer-instrumented. Both focused suites were rerun after the partial-pass and publication-failure regressions were added: 327 peer-cache checks and 322 runtime CLI checks passed in each configuration. The prior executable rejects `--remember-peers` as an unknown option. The optional independent ML-DSA oracle and fuzz targets were not enabled locally.

The cache fixture checks every truncated prefix of a valid two-record cache, invalid checksummed records, mismatched networks and genesis identifiers, normalization, capacity and eviction, duplicate publication, FIFO and symlink rejection. Injected rename failure preserves the previous file and in-memory list and permits retry. The CLI fixture checks actual IPv6 synchronization, partial and refused passes, inbound-only operation, persistence after completion, restart without an explicit peer, lock contention, cache-derived frame-credit rejection and preservation of a damaged cache. A separate read-only code review found no implementation blocker and prompted the failure-path tests. These are development tests; they do not model hostile edits to a writable data directory or establish a power-loss guarantee. The 29-page whitepaper compiled with Tectonic without layout warnings; the changed networking page and its continuation were rendered for inspection.
