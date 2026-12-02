# Attribution

CupidCoin's design and validation research use Satoshi Nakamoto's [Bitcoin whitepaper](https://bitcoin.org/bitcoin.pdf), the [Bitcoin 0.1 archive](https://github.com/0xMagnuz/Bitcoin-v0.1), and [Bitcoin Core](https://github.com/bitcoin/bitcoin). Exact revisions and source paths are recorded in [docs/research.md](docs/research.md).

The transaction format, post-quantum authorization, hash domains, storage and local transport are new CupidCoin code. The UTXO rules, compact-target representation, subsidy structure and cumulative-work model follow the cited Bitcoin designs. The relevant Bitcoin MIT notices are preserved below for that source-based work.

## Bitcoin license notice

Copyright (c) 2009 Satoshi Nakamoto

Copyright (c) 2009-2010 Satoshi Nakamoto

Copyright (c) 2009-present The Bitcoin Core developers

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.

## OpenSSL

OpenSSL implements the cryptographic primitives and is distributed under the [Apache License 2.0](https://github.com/openssl/openssl/blob/openssl-3.5.10/LICENSE.txt). Its sources remain a separate dependency. Binary distribution must include the applicable OpenSSL license and notices.

## SQLite

SQLite supplies the embedded chainstate database. The pinned build uses SQLite 3.54.1; its deliverable library and documentation are [dedicated to the public domain](https://www.sqlite.org/copyright.html). The dependency script compiles the amalgamation with extension loading disabled. Source archive provenance is recorded in [docs/research.md](docs/research.md).

## Standards and vectors

The whitepaper cites NIST FIPS 202, 204 and 205. The ML-DSA tests contain selected public NIST ACVP key-generation, signature-generation and verification cases, together with the ML-DSA-65 verification set from [C2SP Wycheproof](https://github.com/C2SP/wycheproof). Source revisions, hashes and case selections are recorded in [the fixture manifest](tests/data/mldsa65_vectors.json). The generator re-encodes the selected data into a finite binary fixture; it does not alter expected cryptographic values. The NIST data were selected and re-encoded on December 1, 2026. The complete [NIST notice](tests/data/LICENSE.NIST) and [Wycheproof Apache 2.0 license](tests/data/LICENSE.Wycheproof) accompany the fixture.

The optional interoperability tests compile [mldsa-native v2.1.0](https://github.com/pq-code-package/mldsa-native/tree/c9999d77599a9f0f0281ad745ad59a83f177b22c) from a checked source archive. Its implementation uses the public-domain Dilithium reference as a starting point; library files carry their applicable Apache-2.0, ISC or MIT license options. The preparation script preserves the upstream license and file notices beside the fetched source. Test-binary distribution must preserve the applicable notices. This dependency is not linked into the node or core library.

These references do not imply endorsement or certification of CupidCoin by the original authors or standards bodies.

The generic address test strings come from Pieter Wuille's [Bech32 reference tests](https://github.com/sipa/bech32/blob/7a7d7ab158db7078a333384e0e918c90dbc42917/ref/python/tests.py). The [upstream MIT notice](tests/data/LICENSE.bech32-vectors) accompanies the fixture. The generator also uses the pinned Python reference to produce the CupidCoin-specific vectors. The shipped C++ checksum and address codec implements the published BIP 350 specification.
