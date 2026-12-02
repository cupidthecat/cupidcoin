# Encrypted wallet v1 compatibility fixture

`wallet_v1_fixture.hpp` contains a disposable, publicly known ML-DSA-65 key in
the encrypted wallet v1 format. Its seed, password, and derived encryption
key are public test data. This key must never receive funds.

The fixture fixes the bytes needed to recover an existing wallet. The
generator assembles the container independently of CupidCoin's C++ writer,
uses the reference Argon2 library to derive the encryption key, and uses
Libgcrypt to encrypt and authenticate the payload. The test loads the fixed
bytes, checks the exact public key and owner commitment, signs a message,
and rejects wrong passwords, tampering, and a tag computed without the
authenticated header.

## Reproduction

From the repository root, run:

```sh
python3 tests/data/generate_wallet_v1_fixture.py --openssl /path/to/openssl-3.5.10/bin/openssl
```

The default mode compares regeneration with the checked-in header and fails
if they differ. `--write` replaces the generated header and is intended for
reviewed fixture maintenance. Python, the reference `libargon2`, Libgcrypt,
and Python `cryptography` are optional regeneration dependencies. Ordinary
CMake/CTest builds compile the checked-in header and do not need them.

The fixture was generated on December 1, 2026 with these versions:

| Component | Observed version | Role |
| --- | --- | --- |
| Python | 3.12.3 | Container framing and SHA3-384 owner calculation |
| Reference Argon2 | Ubuntu `libargon2-1` package `0~20190702+dfsg-4build1` | `argon2id_hash_raw`, version 1.3 |
| Libgcrypt | 1.10.3; Ubuntu package `1.10.3-2ubuntu0.2` | AES-256-GCM ciphertext and tag |
| Python cryptography | 41.0.7; Ubuntu package `41.0.7-4ubuntu0.4` | Cross-checks Libgcrypt's GCM result |
| cryptography's OpenSSL backend | 3.0.13, January 30, 2024 | GCM cross-check |
| ML-DSA OpenSSL executable | 3.5.10, December 1, 2026 | Fixed-seed key generation and PKCS8/SPKI export |

The ML-DSA executable is the same provider family used by CupidCoin. This
fixture does not provide cross-implementation signature verification.
Argon2 derivation and the primary GCM ciphertext generation use separate
implementations from CupidCoin's OpenSSL wallet. The additional GCM
cross-check uses another OpenSSL version through Python cryptography.

## Fixed inputs and expected values

| Field | Value |
| --- | --- |
| ML-DSA seed | Bytes `00` through `1f`, in ascending order |
| Passphrase | ASCII `CupidCoin public wallet fixture` |
| Salt | Bytes `20` through `2f`, in ascending order |
| Nonce | Bytes `40` through `4b`, in ascending order |
| Argon2id | Version 1.3, three passes, 65,536 KiB memory, four lanes, 32-byte output |
| Derived encryption key | `deefb2e816ad811d64f17eb3f98235cf2b03a5c3e55115da038c33d9eef119e3` |
| Private-key payload | 128 bytes of seed-only PKCS8 PEM from the specified OpenSSL export |
| Authenticated header | `CUPWLT`, version bytes `01 00`, salt, nonce, then 32-bit little-endian payload length |
| Container size | 184 bytes: 40-byte header, 128-byte ciphertext, 16-byte tag |
| Container SHA-256 | `999e86904de459c50fb83646d1da12ce460f6127235a6d497c2591507085757b` |
| Owner commitment | `6ca0c54e831ec4356848005022be0b24ac922eb95327add098d5a714d11ce137518f4465aa3019a6d18b5ecf063580f2` |

The C++ fixture header also records the raw public key and a deliberately invalid tag
computed for the same ciphertext with empty associated data. AES-GCM
encryption bytes are unchanged in that second calculation; the tag differs.
The loader must reject that tag because the header belongs to the
authenticated message.

Wallet v1 has no network-identity field. This fixture makes no claim about
wrong-network rejection or the design of a future public-network wallet.

## Sources

- [RFC 9106, section 4](https://www.rfc-editor.org/rfc/rfc9106.html#section-4) specifies the selected Argon2id profile.
- [Reference Argon2 implementation](https://github.com/P-H-C/phc-winner-argon2) supplies the `argon2id_hash_raw` API.
- [Libgcrypt cipher interface](https://www.gnupg.org/documentation/manuals/gcrypt/Working-with-cipher-handles.html) documents key, IV, associated-data, ciphertext, and tag operations.
- [OpenSSL ML-DSA key documentation](https://docs.openssl.org/3.5/man7/EVP_PKEY-ML-DSA/) describes seed-based key generation and the seed-only PKCS8 format.
- [OpenSSL GCM interface](https://docs.openssl.org/3.5/man3/EVP_EncryptInit/) documents the wallet implementation's authenticated-encryption interface.
