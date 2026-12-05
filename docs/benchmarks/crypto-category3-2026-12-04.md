# Category-3 hash-based signature comparison

The first [signature benchmark](crypto-2026-12-01.md) measured only the
small-signature SHAKE variant of SLH-DSA. This run compares the four
category-3 variants in FIPS 205 against ML-DSA-65 and ML-DSA-87. CupidCoin
currently accepts ML-DSA-65 spends. The other algorithms run only in
the benchmark. [FIPS 205](https://doi.org/10.6028/NIST.FIPS.205) · [FIPS 204](https://doi.org/10.6028/NIST.FIPS.204)

## Payment bytes

Raw key and signature sizes come from the standards and are checked by the
benchmark. A version-one payment with one input and two outputs adds 221
bytes for fixed fields, the input reference, two outputs and witness length
fields. With the present framing, a block with one one-output coinbase and
payments of that shape uses 239 bytes before the payments, then four extra
length bytes per payment. Count the smaller of the 512-signature cap and the
number of payments that fit in 4,194,304 bytes. This models an alternative
using the same framing and limits. The existing decoder requires exact
ML-DSA-65 witness sizes. [OpenSSL key encodings](https://docs.openssl.org/3.5/man7/EVP_PKEY-SLH-DSA/)

| Algorithm | Key bytes | Signature bytes | Payment bytes | Payments per block |
| --- | ---: | ---: | ---: | ---: |
| ML-DSA-65 | 1,952 | 3,309 | 5,482 | 512 |
| ML-DSA-87 | 2,592 | 4,627 | 7,440 | 512 |
| SLH-DSA-192s, SHA2 or SHAKE | 48 | 16,224 | 16,493 | 254 |
| SLH-DSA-192f, SHA2 or SHAKE | 48 | 35,664 | 35,933 | 116 |

## Timed results

Median milliseconds per operation, pooled across three sequential runs. Each
process recorded 40 rounds per ML-DSA set and 12 per SLH-DSA set, after two
warmup rounds per algorithm. The raw results retain every reading, each run's
statistics, and its start time. [Run 1](crypto-category3-2026-12-04/run-1.json) ·
[Run 2](crypto-category3-2026-12-04/run-2.json) · [Run 3](crypto-category3-2026-12-04/run-3.json)

| Algorithm | Samples | Key generation, ms | Sign, ms | Verify, ms |
| --- | ---: | ---: | ---: | ---: |
| ML-DSA-65 | 120 | 0.180 | 0.731 | 0.171 |
| ML-DSA-87 | 120 | 0.244 | 0.811 | 0.259 |
| SLH-DSA-SHAKE-192s | 36 | 164.158 | 1,484.427 | 1.200 |
| SLH-DSA-SHA2-192s | 36 | 60.752 | 658.910 | 0.564 |
| SLH-DSA-SHAKE-192f | 36 | 2.499 | 65.832 | 3.498 |
| SLH-DSA-SHA2-192f | 36 | 0.947 | 27.533 | 1.438 |

SHA2-192s verified fastest among the four SLH-DSA variants on this host and
kept the smaller signature size. SHA2-192f signed about 24 times faster than
SHA2-192s, at the cost of longer verification and space for 138 fewer payments
per block in the size model. These are individual provider calls and an
encoding calculation. They leave transaction validation, end-to-end
throughput, and performance on ARM and lower-power CPUs unmeasured.

## Recovery and migration

Stateful hash-based schemes such as XMSS and LMS must reserve the next
one-time signing index durably before releasing a signature. A chain scan
cannot account for a signature produced offline or exposed in a payment
that never confirmed. A backup or a second signing device can therefore
restore an already used index even when every index in the selected history
is correct. SLH-DSA needs no such index. CupidCoin's existing receive and
change counters still need their own recovery bounds. [RFC 10033](https://www.rfc-editor.org/rfc/rfc10033.html) · [NIST SP 800-208](https://doi.org/10.6028/NIST.SP.800-208)

The initial public draft of SP 800-230 proposes smaller SLH-DSA parameter
sets for limited-use keys, with a ceiling of 2^24 signatures per key.
A chain's confirmed-spend counter cannot enforce that lifetime signing limit.
These measurements use the general-purpose FIPS 205 sets. [NIST SP 800-230 draft](https://doi.org/10.6028/NIST.SP.800-230.ipd)

SHA2-192s is the candidate to carry into a future full-path comparison if a
backup spending scheme is proposed. It gave the lowest verification cost and
shared the highest modeled block capacity among the hash-based variants
measured here. Its median sign time was still about 0.66 seconds for one
input. An offline wallet signing several inputs would do that work for each
input. Choosing an enabled rule also requires cold and warm measurements on
supported hosts, complete block validation and relay measurements, and review
of the exact scheme and migration design.

An alternative spending scheme would need its own wire identifier, canonical
lengths, wallet derivation domain, resource limits, independent vectors and
activation tests. A new scheme applies to outputs created under it. Migration
of existing outputs must spend them under their original rule while that rule
remains safe. [Protocol change process](../protocol-changes.md) · [NIST crypto agility guidance](https://doi.org/10.6028/NIST.CSWP.39-upd1)

## Reproduce

The run used an Intel Core i7-13700H with 20 visible threads under x86-64
WSL2, GCC 13.3.0 and OpenSSL 3.5.10's default provider. Each process ran
the variants in the same order. Host load, scheduling and frequency were
uncontrolled. Every sample used a fresh disposable key and the same
1,024-byte synthetic message and signing context. The timer starts after
operation setup and ends before result checks. Verification imports a
separate public-only key outside the timer. The first round rejects a
modified message, modified signature and wrong context for each algorithm.
The benchmark saves timings and environment metadata.

Run from the repository root. Set `OPENSSL_PREFIX` to the pinned installation
if it lives outside this checkout.

~~~sh
dep=${OPENSSL_PREFIX:-.deps/openssl}
mkdir -p build/crypto
g++ -std=c++20 -O3 -DNDEBUG -Wall -Wextra -Wpedantic -Wconversion \
  -Wsign-conversion -I include -I "$dep/include" benchmarks/crypto_bench.cpp \
  "$dep/lib/libcrypto.a" -pthread -ldl -o build/crypto/crypto_bench
sha256sum benchmarks/crypto_bench.cpp "$dep/lib/libcrypto.a" build/crypto/crypto_bench
revision=$(git rev-parse HEAD)
digest=$(sha256sum benchmarks/crypto_bench.cpp | cut -d ' ' -f 1)
for run in 1 2 3; do
  build/crypto/crypto_bench --compare-slh-category-3 \
    --samples 40 --slow-samples 12 --warmup 2 \
    --source-revision "$revision" --source-sha256 "$digest" \
    > "build/crypto/run-$run.json"
done
~~~

The recorded runs identify the source base before the benchmark change.
The SHA-256 of the measured benchmark source is
`4749c34c45beb8cf20fea323c2049af26e43eeca6835c48ca42341a492a0ca26`. The static libcrypto archive is
`b6288265707441109095238d9d610b23c082f52bfa572ecc5b48c87e6c72e2ee`. The executable is
`0af5927e9a397fe2a9626f39b30ae6c71048fbc6d62dec0b85420de6c50ab038`.
