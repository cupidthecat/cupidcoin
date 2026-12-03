# Recovering an existing ML-DSA owner

[Issue #42](https://github.com/cupidthecat/cupidcoin/issues/42) covers one existing ML-DSA-65 key. Recovery takes the original 32-byte FIPS 204 key-generation seed and an expected CupidCoin owner commitment obtained from a trusted record. A valid length says nothing about entropy. Production key generation still draws its randomness through OpenSSL.

## Import and export

FIPS 204 defines deterministic expansion from the seed. RFC 9881 documents seed-only, expanded-only and combined private key representations. An expanded key can survive without its original seed, so full encrypted backups remain available for these keys. [FIPS 204](https://csrc.nist.gov/pubs/fips/204/final), [RFC 9881 sections 6 and 8](https://www.rfc-editor.org/rfc/rfc9881.html#section-6).

`KeyPair::from_seed` imports the seed via `EVP_PKEY_fromdata`, checks the private key and the pair, and verifies the owner commitment. The seed-only import avoids redundant representations. For existing PKCS#8 imports, the default OpenSSL decoder prefers the seed when both forms are present and ignores its companion in that mode. Recovery verifies the regenerated identity. A separate check of redundant fields would be needed to establish consistency of an arbitrary imported PKCS#8 file. [OpenSSL ML-DSA API](https://docs.openssl.org/3.5/man7/EVP_PKEY-ML-DSA/), [pinned provider code](https://github.com/openssl/openssl/blob/938b2b47eb2a7c2d12fd0f23aa14b560249883ca/providers/implementations/keymgmt/ml_dsa_kmgmt.c).

`KeyPair::recovery_seed` distinguishes a successful query with no retained seed from an unsupported or failed operation. It checks the returned length, regenerates the key, and compares the complete public key before releasing the seed. The owning `MldsaSeed` erases its member buffer upon destruction and after a move. Callers must protect any copies, including the original input. This guarantee excludes provider memory, registers, swap and crash dumps. The existing encrypted wallet format and signing domain remain in use. [Key API](../../include/cupid/crypto.hpp), [implementation](../../src/crypto.cpp).

## Verification

The public import path restores all 25 pinned NIST key-generation fixtures. The tests compare the complete public key and owner, then inspect the saved PKCS#8 structure to compare the seed and all 4,032 expanded-private bytes before provider decoding. The pinned mldsa-native implementation independently compares the public keys and verifies a signature from every restored key. [Seed tests](../../tests/seed_recovery_tests.cpp), [interoperability tests](../../tests/mldsa_interop_tests.cpp), [fixture provenance](../../tests/data/mldsa65_vectors.md).

Other cases cover six invalid lengths, a 32-byte zero fixture, wrong owner, moved-from access, member erasure during transfer and destruction, encrypted round trips, and an expanded-only key restored from a full backup. The provider tests cover three consistent and three inconsistent redundant-component imports via `fromdata`. Restored-key wallet tests cover checked writes, synchronization, close failures, readback and six process exits. Hardware power loss, custom-provider export failures and provider-internal erasure remain outside the exercised set. [Wallet publication tests](../../tests/wallet_file_tests.cpp), [build and test results](../validation.md).

## Wallet-wide recovery candidates

| Candidate | Consequence for CupidCoin |
| --- | --- |
| BIP 32 public child derivation | Depends on elliptic-curve point and scalar operations. Watch-only ML-DSA could use a finite bundle of known public descriptors, which requires a way to extend the bundle. [BIP 32](https://github.com/bitcoin/bips/blob/8455d73ddfd763c1057e176d4919b0b061c786f6/bip-0032.mediawiki). |
| Private derivation with HKDF or SP 800-108 | These KDFs can derive child seeds from inputs including a versioned profile, network, signing scheme, account, receiving/change purpose and index. Encoding and uniqueness need review and independent vectors. A party that obtains the root could derive every child. [RFC 5869](https://www.rfc-editor.org/rfc/rfc5869.html), [SP 800-108 Rev. 1](https://csrc.nist.gov/pubs/sp/800/108/r1/upd1/final). |
| BIP 39 mnemonic or SLIP 39 shares | BIP 39 specifies an entropy encoding and a passphrase-based seed mapping. SLIP 39 specifies threshold backup shares. Either still needs recovery-profile metadata and defined behavior for incorrect passphrases. [BIP 39](https://github.com/bitcoin/bips/blob/8455d73ddfd763c1057e176d4919b0b061c786f6/bip-0039.mediawiki), [SLIP 39](https://github.com/satoshilabs/slips/blob/059d2025c2ca1f6b67d3ba37e189f3588ae040fe/slip-0039.md). |

A wallet experiment can use a uniformly random root, a reviewed private KDF and a versioned recovery record. A finite scan can miss a payment beyond its search window. Restoration needs authenticated high-water marks or a documented discovery and manual expansion procedure. Imported keys need explicit backup coverage because the wallet root cannot reproduce them. Mnemonic choice, passphrase behavior, watch-only export and hardware signing remain separate decisions.

The [private derivation experiment](private-wallet-derivation.md) specifies a regtest-only HKDF profile, independent vectors and the remaining recovery-format work.
