# Serializing the version-one signing message

For each input, the original signer and validator encoded the transaction base and all previous outputs again. Only the four-byte little-endian input index changed. Core now builds one owned buffer before the input loop and changes those four bytes before each callback. Each signature still covers the network, inputs, outputs and every previous output. A wallet can fill the witness fields between callbacks because the transaction base excludes them.

For a message of length _L_ and _n_ inputs this reduces Core's serialization work from _O(nL)_ to _O(L+n)_. Peak temporary space is _O(L)_ in both cases. Pure ML-DSA still absorbs the complete message for each input. Bitcoin's BIP 143 addresses repeated work by changing the signed digest and reusing intermediate hashes. Such a change in CupidCoin would require a different consensus rule and compatibility analysis. The current optimization changes only how Core constructs its existing bytes. [BIP 143](https://github.com/bitcoin/bips/blob/master/bip-0143.mediawiki), [FIPS 204](https://csrc.nist.gov/pubs/fips/204/final), [OpenSSL ML-DSA](https://docs.openssl.org/3.5/man7/EVP_SIGNATURE-ML-DSA/).

The codec test assembles the v1 envelope independently around the canonical base, compares both APIs byte for byte at all 128 input positions and fills witnesses between visits. Consensus tests verify a multi-input payment signed through the single-message API and reject it after a previous amount changes. The benchmark also checks a freshly signed payment at each input count through the ordinary transaction validator before timing verification.

## Paired measurements

Build `signing_transcript_bench` with GCC in Release mode and `-DCUPID_BENCHMARKS=ON`. Run the executable three times. The [archived CSV](../benchmarks/signing-transcript-2026-12-02.csv) adds a run number to each output row. This run used GCC 13.3.0, OpenSSL 3.5.10 and an Intel Core i7-13700H under x86-64 WSL2. The executable's SHA-256 was `a871c8d26d940524de1b5b04d92ddc455929710892175e61036315ea0eb3dfe1`.

The transactions have two outputs. Each process warms both paths once, then records eleven pairs in alternating order. Each interval covers 20 passes for serialization or two passes with signature verification. Divide the interval by its repetition count for time per transaction. Both paths in a pair use the same message bytes, keys and signatures. Keys and signatures are generated afresh for each signed fixture. The verification intervals include the public-key import and provider calls inside Core's verifier. Signing, funding, coin lookups, transaction decoding and disk I/O are outside the timers. Host load and CPU frequency were uncontrolled.

| Inputs | Message bytes across inputs | Separate encoding, µs | Shared encoding, µs | Separate with verification, ms | Shared with verification, ms |
| ---: | ---: | ---: | ---: | ---: | ---: |
| 1 | 303 | 0.67 | 0.72 | 0.195 | 0.195 |
| 8 | 8,808 | 5.21 | 0.73 | 2.34 | 2.15 |
| 32 | 122,784 | 39.08 | 1.45 | 8.44 | 9.31 |
| 128 | 1,891,968 | 634.09 | 5.96 | 43.46 | 40.79 |

The table uses the median of 33 samples per path and input count. Sharing the bytes reduced encoding time in all 33 pairs at each multi-input size. The 128-input verification loop was faster in 22 of 33 pairs. At 32 inputs it was faster in 16 of 33 pairs. These timings quantify the encoder saving and leave end-to-end node throughput open.
