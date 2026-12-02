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

The whitepaper cites NIST FIPS 202, 204 and 205. The cryptography test contains a public NIST ACVP verification fixture with its source revision and case identifiers. These references do not imply endorsement or certification of CupidCoin by the original authors or standards bodies.
