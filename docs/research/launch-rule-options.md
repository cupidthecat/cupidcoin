# Mainnet rules for owner review

These choices are proposals. A decision should record the selected rules and the exact revision that implements them. At this stage the owner can choose a monetary design, block cadence, issuance distribution and authorization policy. The first-block target, exact genesis timestamp and block hash need a later approval after qualification. [Launch requirements](../launch-readiness.md)

## Monetary policy

| Choice at a 600-second cadence | Rule | Consequence |
| --- | --- | --- |
| Fixed lifetime limit | Start at 50 CUP, halve every 210,000 blocks with integer rounding, issue nothing at genesis, and allow the subsidy to reach zero | A maximum of 20,999,949.97690000 CUP if every reward is fully claimed. Transaction fees fund miners after the subsidy ends. |
| Permanent floor | Use the same schedule until a positive floor binds. Use 0.10 CUP per block as the first candidate to test | About 5,256 CUP issued per 365 days at the floor and target cadence, before underclaims. The schedule eventually exceeds 21 million CUP. The floor supplies a predictable quantity of CUP, with purchasing power and miner participation still variable. |

Both candidates use the same fee sequences and demand assumptions in the existing comparison. A permanent floor needs a separately reviewed amount-range and aggregate-accounting design because the current amount limit appears in consensus and wallet code. The floor deserves a specific value and security-budget review before implementation as a launch rule. The fixed limit is a simpler first-release candidate if bounded issuance is the priority. The floor is a candidate if recurring miner subsidy is the priority. [Matched fee comparison](miner-budget-2026-12-02.md) · [Fixed-interval consensus parameters](https://github.com/bitcoin/bitcoin/blob/v30.0/src/kernel/chainparams.cpp) · [Example permanent subsidy](https://docs.getmonero.org/technical-specs/)

## Block cadence and reward maturity

The first three rows keep the target calendar period of a halving, about four years, and the same scheduled issuance rate at the start. The exact lifetime sums differ from integer rounding and skipping genesis. Halvings occur at block heights, and actual time depends on the arrival of blocks.

| Block target | Initial reward | Blocks per halving | Lifetime issuance under a cap | Equivalent floor per block |
| --- | ---: | ---: | ---: | ---: |
| 600 seconds | 50 CUP | 210,000 | 20,999,949.97690000 CUP | 0.10 CUP |
| 300 seconds | 25 CUP | 420,000 | 20,999,974.95380000 CUP | 0.05 CUP |
| 150 seconds | 12.5 CUP | 840,000 | 20,999,987.40760000 CUP | 0.025 CUP |

The exact cap calculation uses eight decimal places. If `R` is the initial subsidy in atomic units and `H` is the halving interval, sum `(H - 1) * R + H * sum(R >> i for i in range(1, R.bit_length()))`. At all three cadences the illustrative floor first binds in era nine and produces 5,256 CUP per 365 days at target spacing. Shorter blocks change relay pressure, the fraction of work that goes stale, and the share of scarce bandwidth and validation time devoted to headers and rewards. Measure propagation and validation overhead across independent peers before choosing a shorter target. Zcash used an explicit reward and height conversion when it shortened its interval. [Zcash cadence changes](https://zips.z.cash/zip-0208) · [25-second schedule](https://zips.z.cash/zip-0218)

The current 512-signature limit admits up to 512 payments of the measured one-input, two-output shape in one block. A full block of that shape occupies 2,809,071 bytes. At one such block every 600, 300, or 150 seconds, the corresponding annual body volume is about 148, 295, or 591 GB in decimal units. These figures exclude indexes and stale blocks. They describe one workload and give a data-volume comparison, with multi-input payments using more of the signature allowance. [Transaction sizes and assumptions](miner-budget-2026-12-02.md#issuance-and-fee-sensitivity)

Keep coinbase maturity as a separate decision. At 600 seconds, a 60-block delay targets 10 hours, a 100-block delay targets 16 hours 40 minutes, and a 144-block delay targets 24 hours. A 300-second network needs 200 blocks to retain the same target delay as 100 at 600 seconds. The current validator allows a reward mined at height `h` to be spent in a block at `h + maturity` or later. The recipient's payment confirmation policy is a separate choice. A 100-block starting point at 600 seconds gives a familiar operating rule to rehearse on test networks. [CupidCoin transaction validation](../../src/consensus.cpp) · [Bitcoin coinbase maturity](https://github.com/bitcoin/bitcoin/blob/v30.0/src/consensus/consensus.h)

## Distribution, startup and security

| Decision | Starting proposal | Alternative and what it costs |
| --- | --- | --- |
| Who gets the first issuance | Empty genesis and miner-earned issuance from block one. All claimable fees go to miners. | Study a bounded development share, for example 5% of scheduled subsidy for the first two target years. It requires published recipients, start and stop heights, custody rules and accounting for the lower miner reward. A premine would require its own allocation and distribution rules. |
| Initial issuance rate | Full block-one subsidy with a widely announced, permissionless start. | Study a linear ramp to the full reward over the first target week. That is 1,008 blocks at a 600-second cadence. Decide whether the difference remains unissued or is redistributed and show the exact effect on lifetime supply. A slow start cannot ensure independent miners. |
| Proof of work and adjustment | SHA3-384 and per-block ASERT, already exercised on testnet. Choose the initial target and ASERT half-life after measuring expected launch hash rate, timestamp behavior and abrupt miner entry or exit. | Test a slower or faster ASERT response on the same workloads before changing the policy. A new proof-of-work scheme also needs independent implementations, miner software, cross-platform resource measurements and a hardware concentration review. |
| Spend authorization | Pure ML-DSA-65 in the existing commitment model. Keep an explicit scheme identifier and publish a migration process. | ML-DSA-87 has larger keys and signatures and changes the validation budget. An optional SLH-DSA spend type gives an alternative set of assumptions with larger witnesses and requires a network upgrade, wallet support and a migration path. |
| Payment visibility | Launch with transparent amounts and explicit address rotation. | A shielded pool needs a reviewed post-quantum authorization and confidentiality design, conservation checks, key recovery, scanning and a migration plan. These are separate from the selection of the transparent spend signature. |
| Upgrades | Publish a versioned proposal with test vectors, a precise activation rule, compatibility expectations and tests on both sides of activation, including reorgs. | Choose any future signaling or lock-in mechanism in the proposal for that upgrade. Genesis and signed transactions need distinct chain identities, and future incompatible spend rules should bind an explicit ruleset identifier. |

Derive the initial height-one target from measured launch hashrate and the target interval. For an ideal uniform 384-bit proof hash, a target `T` accepts `(T + 1)/2^384` of trials. Consider stale blocks and timestamp behavior before proposing a compact target, then compare the forecast with observed block intervals as other miners join. The public testnet uses a 60-second interval, its own initial difficulty and a 12-block maturity period. [Testnet rules](testnet-v1.md) · [ASERT](https://upgradespecs.bitcoincashnode.org/2020-11-15-asert/) · [FIPS 204](https://csrc.nist.gov/pubs/fips/204/final) · [FIPS 205](https://csrc.nist.gov/pubs/fips/205/final)

## Measuring the inaugural miner

Build with `-DCUPID_BENCHMARKS=ON` in Release mode. The benchmark uses the
same bounded SHA3-384 search as the worker. It times a fixed nonce range on
a synthetic non-genesis header with no valid parent. It opens no wallet,
block store, or network connection.

```sh
cmake --build build --target pow_hashrate_bench
build/pow_hashrate_bench 4000000
```

For a native Windows measurement, configure the Windows wallet-storage
build with `-DCUPID_WALLET_STORAGE_TESTS_ONLY=ON -DCUPID_BENCHMARKS=ON` and
the pinned Windows OpenSSL library. Build the same target with
`--config Release` and run `build/Release/pow_hashrate_bench.exe 4000000`.
The integrated node and worker use the Linux/WSL build.

On December 5, 2026, both Release builds ran on the same Intel Core
i7-13700H with the Windows High performance power plan. Each platform
performed five single-threaded samples of 4,000,000 hashes, with the run
order alternated between platforms. Both used OpenSSL 3.5.10. The medians
were 907,493 hashes/s with native Windows and MSVC 19.43 (OpenSSL built
without assembly), and 1,371,570 hashes/s with WSL 2 and GCC 13.3.
A separate 120,000,000-hash WSL sample sustained 1,406,550 hashes/s for
85.3 seconds. These measurements compare the complete build
configurations. The one-worker WSL median gives compact target
`0x2d053813` as a starting point for discussion at 600 seconds per block.
The actual block-one target is subject to approval.

Repeat the measurement at the intended worker count with the machine in
its launch power mode. Keep the binary digest, compiler, dependency versions,
hardware, per-run attempt counts and elapsed times. Use aggregate sustained
hashrate `R` of the intended miners. The estimate
`floor(2^384 / (600 * R)) - 1` gives the raw candidate. Convert it to the
canonical compact encoding, decode it again, and compute the expected time
from the rounded target. Report how the proposal behaves when the planned
miner slows down or goes offline. Hashrate alone determines neither the ASERT
half-life nor the allowed future timestamp skew.

## The approval sequence

The owner can record the chosen schedule or floor, cadence, maturity, initial distribution, startup reward policy, proof of work and spend authorization as decisions in principle. State which parameters remain subject to measurement. Once the core, whitepaper and test-network qualification are complete, review the exact genesis plan and ask for explicit authorization to create and mine the block. Independently reproduce the genesis bytes and network identifier before building the first mainnet client against them.

Ask separately before activating mainnet, before the owner starts inaugural mining and before preparing the first real payment. The owner provides a payout address from a wallet they control and later designates the payment recipient, amount and fee. The recipient should confirm their own mainnet address before the owner signs. If block one is the source and maturity is 100, the earliest block that can include the spend is height 101. [Launch sequence](../launch-readiness.md)
