# Private-test deterministic wallet profile

December 3, 2026

This is an experimental profile for the isolated private integration network, not a production recovery standard. The existing CHD regtest envelope and derivation vectors are unchanged. A caller selects the expected network independently of the input file or payment request.

## Derivation and authenticated storage

The 48-byte root and HKDF-SHA384 construction follow the existing [regtest derivation](private-wallet-derivation.md). Private-test uses the ASCII salt `CupidCoin/private-test-wallet-root/v1` and a little-endian network identifier of `0x43555049` in the 15-byte information field. Account, purpose, scheme and index retain their existing meanings. HKDF is described in [RFC 5869](https://www.rfc-editor.org/rfc/rfc5869.html), particularly section 3.2 on the context carried in the information field. [NIST's PQC FAQ](https://csrc.nist.gov/Projects/Post-Quantum-Cryptography/faqs) recognizes retained ML-DSA key-generation seeds as an alternative key representation; that does not certify this hierarchical composition. Unlike the elliptic-curve public derivation in [BIP 32](https://bips.dev/32/), this design requires private root material to derive child keys. It exports finite public commitments, not an extended public key.

The CHDI file uses the same Argon2id parameters, AES-256-GCM encryption and atomic publication boundary as CHD. Its exact 113-byte layout is:

| Offset | Length | Field |
| --- | --- | --- |
| 0 | 8 | ASCII `CUPHDI`, byte 1, byte 0 |
| 8 | 16 | Random salt |
| 24 | 12 | Random nonce |
| 36 | 4 | Little-endian ciphertext length (57) |
| 40 | 57 | Encrypted root, receive and change u32 counters, and suspension byte (0 or 1) |
| 97 | 16 | GCM authentication tag |

The header is associated data, and the format identifier is prepended to the Argon2id salt. Loaders require the exact expected profile and length and reject invalid counters or suspension values even when authenticated. New random-root vaults are active. Restore, backup and explicit root-import destinations are suspended. The source of a backup is not changed.

## Recovery safety

An old authenticated copy is not proof of current issuance state. The gap-limit procedure in [BIP 44](https://bips.dev/44/) relies on wallet behavior and historical transaction evidence; a never-funded address has no evidence on-chain. In private-test, a suspended vault can preview and scan explicit receive/change bounds, authenticate previously issued owners and advance counters monotonically, but the ordinary issue and payment-signing paths reject it. The optional [persistent history scan](persistent-wallet-history.md) provides the same read-only recovery semantics, verifies the entire selected source on open, and rejects a cache or vault from another network. Only a separate explicit resume operation with independently established nondecreasing bounds clears suspension. The operator must retire competing issuing copies. Neither this flag nor encryption prevents an actor with the root from deriving keys, proves that another active copy was retired, or detects rollback to a copied active envelope. An unknown bound is a reason to keep issuance suspended.

The version-three offline request encoding is unchanged. Private-test requests require an independently selected private-test network for the unsigned transaction and every parent. The signer verifies parent identifiers, prevouts, reviewed transaction ID, recipient, fee, amount, selected keys and designated change before signing. The parent bytes prove the contents at the referenced identifier, not inclusion, maturity or unspent status. The connected node validates independently. Version-two requests and legacy CPW remain regtest-only.

## Evidence and limitations

The targeted GCC release and Clang ASan/UBSan builds passed thirteen suites each, including independent derivation vectors for both profiles, encrypted-vault interruption and corruption tests, private CLI integration, existing regtest signing, scalable wallet and watch queries. The private CLI test funds two derived owners, prepares a reviewed request on one node, signs offline, rejects altered parents and mismatched profiles, relays to another node, mines and synchronizes its confirmation, then scans and explicitly resumes a stale backup with independently known bounds. It checks that spent-only receipts are found and never-funded issued indices are not inferred from history. These are disposable, local Linux fixtures, not public network qualification or independent cryptographic review. Native filesystem publication beyond validated Linux filesystems, hardware key protection and private-test local RPC/GUI integration still need work.
