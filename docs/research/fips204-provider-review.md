# FIPS 204 errata and the pinned signing provider

This review traces the July 31, 2026 potential updates to the FIPS 204 standard against the OpenSSL 3.5.10 source used by CupidCoin. The entries are proposed editorial and technical corrections. The published standard still governs. [FIPS 204](https://csrc.nist.gov/pubs/fips/204/final) · [Potential updates](https://csrc.nist.gov/files/pubs/fips/204/final/docs/fips-204-potential-updates.xlsx)

| Location | What the pinned provider does |
| --- | --- |
| Sections 2.5 and 7.5 | The NTT uses butterfly operations over roots of unity. Direct evaluation of all 256 monomials matched every forward transform value in the probe below. |
| Sections 6.2 and 6.3 | The pure-signature path constructs the context-prefixed message before signing or verification. The internal operation hashes the public-key hash followed by that encoded message to obtain the message representative. |
| Cross-references and Section 2 | The two entries correct document links and typography. |
| Section 3 | Both internal paths hash the message representative before the encoded high bits when forming the challenge. |
| Section 5 | Entropy failure returns failure from the random key generation and hedged-signing paths. CupidCoin also checks whether its EVP signing call returned success and the expected signature length. |
| Section 6 | The provider rounds the public-key polynomial vector with its power-of-two rounding routine. Hints are polynomial vectors. The verifier derives the challenge in the same order as the signer. |
| Section 7 | Both internal signing and internal verification encode the high bits before forming their challenge. |
| Appendix A | The provider uses an unsigned Montgomery reducer with a positive input range. With canonical coefficients its multiply inputs are below twice the square of the modulus. This is inside the reducer's positive input interval. The inverse identity-product probe covers the reduction path through multiplication and inverse transformation. |
| Section 5.3 | Public verification returns failure for invalid input. The CupidCoin wrapper also distinguishes provider errors that leave a fatal diagnostic from an invalid signature. |
| Section 7.4 | The provider constrains `UseHint` to the exact high-bit encoding range. Exhaustive comparisons against the standard's decomposition and modular adjustment matched for both possible hint bits and both supported gamma values. |
| Section 4 and Appendix C | The provider's signing rejection loop has no explicit attempt limit. The change from 814 to 821 applies when an implementation chooses a cap. Wallet signing remains synchronous and the application has no separate deadline for this call. |

The source trace uses commit `938b2b47eb2a7c2d12fd0f23aa14b560249883ca`. [Signing and verification](https://github.com/openssl/openssl/blob/938b2b47eb2a7c2d12fd0f23aa14b560249883ca/crypto/ml_dsa/ml_dsa_sign.c) · [Entropy selection](https://github.com/openssl/openssl/blob/938b2b47eb2a7c2d12fd0f23aa14b560249883ca/providers/implementations/signature/ml_dsa_sig.c) · [Key generation](https://github.com/openssl/openssl/blob/938b2b47eb2a7c2d12fd0f23aa14b560249883ca/crypto/ml_dsa/ml_dsa_key.c) · [Number-theoretic transform](https://github.com/openssl/openssl/blob/938b2b47eb2a7c2d12fd0f23aa14b560249883ca/crypto/ml_dsa/ml_dsa_ntt.c) · [Key compression and hints](https://github.com/openssl/openssl/blob/938b2b47eb2a7c2d12fd0f23aa14b560249883ca/crypto/ml_dsa/ml_dsa_key_compress.c) · [CupidCoin verification and signing](../../src/crypto.cpp)

## Reproduce the arithmetic comparisons

Run the [standalone probe](data/fips204-provider-review/probe.c) from the repository root using the pinned static Linux dependency built by the OpenSSL bootstrap in the README. Set `OPENSSL_PREFIX` to that dependency's installation prefix.

```sh
cc -std=c11 -O2 -Wall -Wextra -Werror \
  docs/research/data/fips204-provider-review/probe.c \
  "$OPENSSL_PREFIX/lib/libcrypto.a" -pthread -ldl -o /tmp/cupid-fips204-probe
/tmp/cupid-fips204-probe
```

The probe compares 65,536 NTT values against direct evaluation at the corrected roots. It checks 65,536 recovered coefficients after multiplying each transformed monomial by the transform of one and applying the inverse. It also compares 33,521,668 hint results, covering every field element for both hint bits and both gamma values. The probe uses internal provider symbols and is tied to this source pin.

GCC 13.3 and Clang 20.1.2 produced the same results on x86-64 Linux under WSL2. Both probe builds linked the same OpenSSL 3.5.10 static library. The source archive matched SHA-256 `809c73022dfbda5dc7c6c6908cb838d59cbbace61c02f4e6b5cbf0b3c456ca03`. The FIPS PDF matched `57239b9f84c03227eda3ca0991204dc7764c79af9ce2e6824eda774918d46b6b`, and the potential-updates workbook matched `5bc93ce63bc647e6d1d456cb2d3a171426c15aca4a7a0e0edd40d08b7a34c793`.

The comparisons cover valid arithmetic inputs to the named functions. Left for the independent review are provider-internal failure injection, signing latency under adverse conditions, side-channel behavior and other platform builds. [Release review requirements](../production-review.md)
