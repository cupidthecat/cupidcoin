# Private derivation of regtest wallet keys

An encrypted single-key wallet can restore its original ML-DSA seed. A wallet with receiving and change addresses also needs a reproducible way to choose distinct seeds. The [existing seed recovery study](mldsa-seed-recovery-2026-12-02.md) identifies private derivation as a candidate. This experiment defines and tests one such construction. No command creates a wallet root or uses this profile to manage funds.

## Alternatives and assumptions

[RFC 5869](https://www.rfc-editor.org/rfc/rfc5869.html), sections 2 and 3, specifies HKDF and explains the role of context in its expand step. [NIST SP 800-108 Rev. 1](https://csrc.nist.gov/pubs/sp/800/108/r1/upd1/final) provides alternative HMAC, CMAC and KMAC derivation methods. HKDF with HMAC-SHA384 uses the existing OpenSSL dependency, needs only one expansion block for a 32-byte child, and avoids designing a new primitive. This is a construction to evaluate, not a NIST-approved wallet specification. [FIPS 204](https://csrc.nist.gov/pubs/fips/204/final) defines ML-DSA key generation from a 32-byte seed.

BIP 32 derives public descendants through elliptic-curve arithmetic that the ML-DSA scheme does not supply. A private root and finite exported sets of public owner commitments are a possible alternative for watch-only use. The sets would need authenticated origin and range metadata and a method of extension. [BIP 32](https://github.com/bitcoin/bips/blob/8455d73ddfd763c1057e176d4919b0b061c786f6/bip-0032.mediawiki).

## Experimental profile

The root is exactly 48 bytes drawn uniformly from a secure random source, kept independently of individual 32-byte ML-DSA seeds. The larger root is an experimental choice; it does not raise the strength of an individual child above the limits of its 256-bit seed or signature algorithm. The constructor checks length only. A caller cannot infer entropy from an accepted input.

| Field | Encoding |
| --- | --- |
| Salt | ASCII `CupidCoin/regtest-wallet-root/v1`, excluding the terminating NUL |
| Network | `0x43555052`, u32 little endian |
| Signature scheme | `1` (ML-DSA-65), u16 little endian |
| Account | u32 little endian |
| Purpose | `0` for receiving, `1` for change, one byte |
| Index | u32 little endian |

The 15-byte `info` value concatenates the last five fields in the order shown. All other purpose values fail. The label is a fixed public domain separator; because the input is required to be uniformly random, the profile does not depend on the label providing entropy. This allows deterministic recovery without a separately backed-up salt.

```
PRK  = HMAC-SHA384(salt, root)
seed = HMAC-SHA384(PRK, info || 0x01)[0:32]
```

The implementation uses OpenSSL HKDF extract-and-expand with the parameters above. Fixed widths prevent ambiguous encodings of distinct paths. Only the regtest network and its existing signing scheme are supported. No public network profile or cross-network root reuse is authorized. The owning root cannot be copied or moved and erases its member buffer on destruction. The temporary child buffer is erased on both success and failure; returned `MldsaSeed` objects retain their existing erasure behavior. This does not establish erasure of every provider-internal copy, register, swap page or crash dump.

Every path is derived directly from the root, without intermediate account keys. A root compromise exposes all descendants. Under the pseudorandom-function assumption for HKDF, disclosure of a single child seed should not reveal the root or sibling seeds; the experiment does not prove that assumption against every classical or quantum attacker. Distinct paths are not a mathematical guarantee of distinct 256-bit outputs.

## Recovery requirements before integration

- Choose a versioned, encrypted root format and a backup representation. BIP 39 directly encodes at most 256 bits of entropy; a 48-byte root cannot simply be written as a standard BIP 39 mnemonic. Compare a standard mnemonic-to-root mapping with authenticated binary backups and reviewed threshold backup schemes. Specify what happens if a passphrase is wrong. [BIP 39](https://github.com/bitcoin/bips/blob/8455d73ddfd763c1057e176d4919b0b061c786f6/bip-0039.mediawiki).
- Persist issued account and address indices before exposing the corresponding addresses. Define bounds, exhaustion behavior, interrupted publication and recovery of gaps. A scan of a finite address range alone cannot establish that no funds exist outside it.
- Bind restored recovery records to expected owner commitments and retain a recovery path for imported keys that the root cannot reproduce. `KeyPair::from_seed` still requires an expected owner and does not create a new wallet identity from an unchecked recovery record.
- Define descriptor export, offline signing and root compromise procedures. Avoid granting a watch-only process the secret root. Obtain independent review of the derivation and recovery protocol before treating any profile as permanent.

The code and tests in this experiment do not change the existing wallet file, create a first client, activate a network, or establish public genesis parameters.

## Validation

The [C++ test](../../tests/wallet_derivation_tests.cpp) derives 252 disposable fixture seeds across three roots, six accounts, two purposes and seven indices. The [Python comparison](../../tests/wallet_derivation_vectors.py) computes RFC 5869 extract and one-block expand using `hmac.digest` and an independently assembled little-endian transcript. It compares every output and checks for repeated seeds in this finite set. Additional cases reject invalid root lengths and purposes, check that the root owns its input, and inject a failed provider call that writes a partial result. The Linux linker wrapper observes erasure of that failed output before the caller receives an error. This comparison tests the construction and encoding, not an independent implementation of SHA384 itself.

The optional [independent ML-DSA suite](../../tests/mldsa_interop_tests.cpp) expands receiving and change seeds using the pinned mldsa-native implementation, verifies recovery against the independently computed owners, and checks signatures and wrong-owner rejection. It uses disposable fixture material, not launch funds or production wallet secrets.

On December 2, 2026, both WSL x86-64 builds passed all 36 configured CTest suites in focused and remaining runs: GCC 13.3 Release and Clang 18.1 Debug with AddressSanitizer, UndefinedBehaviorSanitizer and leak detection. The optional interoperability suite was then built separately with both compilers and passed 1,087 checks per build. Each build used OpenSSL 3.5.10 and SQLite 3.54.1. A first attempt to reuse temporary WSL build directories found the system OpenSSL 3.0.13 instead of the required version; fresh configurations with the pinned library paths resolved that setup failure. The OpenSSL library itself was not sanitizer-instrumented. These are local development results; they do not establish a production wallet or independent security review.
