# Difficulty response to abrupt changes in hash rate

This offline study for [issue #6](https://github.com/cupidthecat/cupidcoin/issues/6) compares the current interval calculation with an ASERT candidate. The executable's regtest chain still uses a fixed target. The study assigns no network identity, launch parameters or mining rewards.

## Rules and inputs

For a uniformly distributed 384-bit hash, a positive target \(T\) admits \((T+1)/2^{384}\) of possible hashes. The interval rule uses the last target and a clamped timestamp difference at the scheduled boundary. ASERT uses a fixed anchor target \(T_0\) and changes it approximately by \(2^{e/\tau}\), where \(e\) is the signed difference between elapsed and scheduled seconds and \(\tau\) is the half-life. The Bitcoin Cash specification anchors to the timestamp of the anchor's parent. Its integer approximation truncates the exponent division toward zero, then splits the result into an integer shift and a nonnegative fraction. The study follows these rules and rounds back to CupidCoin's compact target before each solve. [ASERT specification, version 0.6](https://upgradespecs.bitcoincashnode.org/2020-11-15-asert/), [CupidCoin interval implementation](../../src/pow.cpp).

Each simulated branch starts with a synthetic anchor at height 1, target bits `0x2f010000`, parent timestamp zero and initial 600-second cadence. At height 256, hash rate becomes eight times the original level or one eighth of it. One scenario applies the current 7,200-second future allowance to every reported timestamp after the drop. Header times also exceed the median of the preceding 11, or all available when fewer exist. A simulated solve takes the expected time rounded up to an integer second. The model uses a constant amount of expected work per solve and omits mining variance, message delivery, strategic switching, local clock disagreement and competing branches. The target limit is a simulation bound.

## Results

The times below are elapsed wall seconds from the start of the shock block to the first solve within 540–660 seconds. The first hit can be transient. With an eightfold drop, every rule initially needs 4,800 seconds in this model. Neither adjustment can observe the drop before the first new block.

| Rule | 8× rise | 8× drop | 8× drop with future stamps | Second solve, ordinary / future-stamped drop |
| --- | ---: | ---: | ---: | ---: |
| 2,016-block interval | 737,401 | 10,869,816 | 10,869,816 | 4,800 / 4,800 |
| ASERT, 1 h | 11,280 | 21,812 | 5,877 | 2,138 / 535 |
| ASERT, 6 h | 67,463 | 132,141 | 123,093 | 4,195 / 3,330 |
| ASERT, 48 h | 539,616 | 1,056,882 | 1,049,128 | 4,720 / 4,586 |

A shorter half-life follows the change faster and responds more to individual timestamps. A 7,200-second timestamp increase multiplies the ideal 1-hour candidate target by four before target bounds and compact rounding. The interval increase hits the fourfold clamp at its first adjustment in both drop scenarios. The constant timestamp bias then cancels between later pairs of interval endpoints. Bitcoin Testnet 4 treats boundary timestamps and its minimum-difficulty exception explicitly after the preceding test network's block storms. Those rules are specific to its interval adjustment. [BIP 94](https://github.com/bitcoin/bips/blob/8455d73ddfd763c1057e176d4919b0b061c786f6/bip-0094.mediawiki).

ASERT remains a candidate. A fast half-life should advance only after stochastic runs and competing-branch tests measure variance, low-hashpower stalls, timestamp effects and work accumulated over equal wall time. Also compare a windowed candidate such as LWMA under the same conditions. A minimum-difficulty exception needs its own analysis because it changes the proof required for candidate timestamps. [LWMA proposal and variants](https://github.com/zawy12/difficulty-algorithms/issues/3).

## Reproduction

The unmodified [Bitcoin Cash Node inputs](https://download.bitcoincashnode.org/misc/data/asert/test_vectors/) contain 14,000 expected compact targets across 12 runs. They exercise its 256-bit rule, including negative elapsed times and cases across signed integer boundaries. Seven synthetic cases separately exercise the 384-bit range. The native check compares all 12,285 modeled interval decisions with `cupid::required_bits` in the current C++ core. The Python candidate ASERT path has no network integration.

Run the following from the checkout with Python 3 and a build configured with `-DCUPID_BENCHMARKS=ON`. The commands use Bash, curl and GNU coreutils.

```sh
mkdir -p build/asert-vectors
curl --fail --retry 2 -sS --output-dir build/asert-vectors -O \
  'https://download.bitcoincashnode.org/misc/data/asert/test_vectors/run[01-12]'
(cd build/asert-vectors && sha256sum -c ../../docs/benchmarks/asert-vectors.sha256)
python3 contrib/difficulty-study.py --vectors build/asert-vectors \
  --interval-trace build/interval-trace.tsv > build/difficulty-response.json
cmp build/difficulty-response.json docs/benchmarks/difficulty-response-2026-12-02.json
cmake --build build --target difficulty_interval_check
build/difficulty_interval_check < build/interval-trace.tsv
```

The [recorded result](../benchmarks/difficulty-response-2026-12-02.json) retains the per-run counts and per-scenario results, including the final compact targets. The [digest file](../benchmarks/asert-vectors.sha256) identifies the inputs fetched on December 2, 2026.

Python 3.12.3 reproduced the JSON byte for byte. GCC 13.3 Release and Clang 18.1.3 Debug with ASan and UBSan both passed the existing consensus suite and matched every interval decision. A control that changed the expected bits by one at the first retarget failed there. The compiled comparator checks the interval rule only. The upstream vector match exercises the Python ASERT implementation.

## Seven-day partition

In a second experiment two groups start from the same height-one anchor with 60% and 40% of the original hash rate. Each mines on its own tip for exactly seven days of simulated wall time. Interarrival times follow an exponential distribution with the mean scaled by the group's hash rate and the current rounded target. The next solve past the cutoff receives no credit. Header times use whole wall-clock seconds and advance past the median of up to eleven ancestors. Independent seeded streams supply arrivals for each group, with the same streams reused across rules. Targets and credited work use integers. Floating point supplies the simulated arrival times only.

| Rule | Blocks on 60% side, summed over 64 runs | Blocks on 40% side | Taller branch lost on work |
| --- | ---: | ---: | ---: |
| Interval | 38,334 | 25,885 | 0 / 64 |
| ASERT, 1 h | 64,195 | 63,944 | 4 / 64 |
| ASERT, 6 h | 62,751 | 61,433 | 0 / 64 |
| ASERT, 48 h | 52,250 | 43,454 | 0 / 64 |

The 60% side accumulated more credited work in every sampled pair. With one-hour ASERT, the smaller group sometimes produced more blocks because its own difficulty fell further. At reunion a node comparing only heights would have picked the lower-work branch in four runs. The model compares tips at the cutoff. It omits wire synchronization, post-reunion mining, orphan propagation, fee demand and strategic miner behavior. These sample frequencies cannot supply a settlement probability for CupidCoin.

Reproduce the [partition results](../benchmarks/difficulty-partitions-2026-12-02.json) with Python 3.12.3 from the repository root. The output includes both groups' accumulated work. The interval did not reach a retarget on either side during these runs, giving a check on the accounting. Multiplying each group's block total by the initial work of 65,535 reproduces its recorded work exactly.

```sh
python3 contrib/difficulty-study.py --partitions > build/difficulty-partitions.json
cmp build/difficulty-partitions.json docs/benchmarks/difficulty-partitions-2026-12-02.json
```

## Compact targets and credited work

For exponent `e` and unsigned magnitude `m`, the represented integer is `floor(m * 256**e / 256**3)`. Core places each of the three magnitude bytes at its corresponding offset in the 48-byte big-endian target. It discards bytes below the units position, rejects a nonzero byte above the top position, and re-encodes the result to check the original word. This preserves the possible leading zero used for sign padding. Bitcoin Core uses a 256-bit range and returns separate sign and overflow flags. CupidCoin retains its own 384-bit range and canonical encoding rule. [Bitcoin Core compact representation](https://github.com/bitcoin/bitcoin/blob/f0de87f040621468b956f01f526a43a010310501/src/arith_uint256.cpp).

The Python oracle expands the number with arbitrary-precision integers, derives the shortest unsigned byte string, adds sign padding when needed and computes credited work independently. It covers all 256 exponents, magnitudes bordering each bit position, both sign settings, and a deterministic sample of full words and targets. The earlier and revised cores agreed with Python on all 10,037 accepted targets, their 512-bit work encodings and 41,835 rejections. The Linux test then refuses `BN_new` and checks the same previously valid regtest header. The earlier core reports false. The revised check still validates the header. Computing block work and performing retarget arithmetic continue to use OpenSSL large integers.

The [timing samples](../benchmarks/compact-target-decode-2026-12-02.csv) cover 200,000 valid decodes per sample. One GCC 13.3 Release test object was linked separately with the earlier core at `71c1e6b` and the revised core. Four rounds collected seven samples per variant, alternating process order and binding each process to logical CPU 0 on WSL x86-64. Other host work continued. The medians were 439.94 and 18.62 ns per decode, respectively. Each earlier sample made 200,000 calls to `BN_new`; the revised samples made zero. Every checksum was 25,088,320. The timer excludes header hashing, chain-work division, networking, storage and block-body validation.

Run `ctest --test-dir build -V -R '^compact_target$'` for the integer comparison and Linux allocation check. Run `taskset -c 0 build/compact_target_tests --profile` for the decoding workload.

## Native height-one ASERT candidate

An explicitly parameterized node can use ASERT with height one as its anchor,
the configured initial bits as the anchor target, and the genesis timestamp
as the anchor's parent time. Genesis uses the proof-of-work limit and height
one uses the initial bits. For the next block after a parent at height `h >= 1`,
the schedule error is `parent_time - genesis_time - h * target_spacing`. The
parent's own difficulty does not become a new anchor after a fork. Regtest
and private-test continue to use fixed targets. The candidate has no named
CLI profile or public network identity.

The core computes the exponent with signed large integers and divides toward
zero. It takes the floor of the whole part before evaluating the published
16-bit cubic. Shifts are bounded before conversion to native integers. The
result is clamped to the positive target range and the configured limit,
then encoded canonically. Block validation and mining share the calculation.
Header-page validation uses the supplied branch's parents. ASERT needs only
the usual median-time ancestry window because its anchor inputs are fixed.
The chainstate parameter record includes the half-life and initial bits.
Profiles without the schedule retain their previous record encoding.

The native test covers all 65,536 fractional values on both sides of zero,
large signed schedule errors, target clamps and invalid parameters. It also
accepts the pinned external vectors. The comparison translates each anchor
height to one and shifts both timestamps by the same amount so they fit the
native unsigned fields. It uses the compact words from the published vectors
as expected results. [ASERT specification and vectors](https://upgradespecs.bitcoincashnode.org/2020-11-15-asert/).

```sh
cmake --build build --target asert_target_tests network_tests
ctest --test-dir build --output-on-failure -R '^(asert_target|network)$'
python3 tests/asert_vectors.py build/asert_target_tests --upstream build/asert-vectors
```

The TCP fixture rejects a full header page containing a block with valid
proof at the wrong target. It saves the first two blocks of a competing
branch, reopens the node and continues across multiple pages. A 35-block
branch replaces a 40-block branch because it carries more work. The fixture
also rejects attempts to reopen its database with different ASERT settings.
Selecting a public half-life, allowed future timestamp skew, launch target,
genesis and network identity requires separate testnet decisions and evidence.
