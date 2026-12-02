# Selecting inputs for an explicit-fee payment

The original wallet searched the resident UTXO map in outpoint order, visiting other owners' coins along the way. It stopped after 128 eligible inputs even if a later coin could cover the full payment by itself. With ML-DSA-65, each additional ordinary input carries a 1,952-byte public key and a 3,309-byte signature. Choosing an unnecessary input has a measurable cost in bytes and verification work.

Core now reads the wallet's owner range at one selected tip. It checks the stored rows against the resident ledger and excludes immature coinbase outputs and pending reservations. The caller still supplies the fee in atomic units. Bitcoin Core's effective-value selection accounts for the cost of spending an input under a fee rate. Adopting that model would require a distinct fee-rate interface and change-cost policy here. [Bitcoin Core wallet selection](https://github.com/bitcoin/bitcoin/blob/e3a72a374435ad3266c8931846bbcdb7b0e5e7c2/src/wallet/coinselection.h).

Let the target be the payment amount plus its checked fee. A sufficient single coin ranks before every insufficient coin. Among sufficient coins the smaller value wins. Remaining coins rank by descending value. Outpoints break equal-value ties. A heap retains the best 128 eligible coins from the scan, and the wallet takes a prefix in rank order. If no single coin covers the target, the sum of the largest _k_ values is at least the sum of any other _k_ values. This gives the fewest inputs among feasible payments with the specified fee. Among multi-input solutions the choice can produce more change than another subset of the same size.

For _m_ eligible coins and input limit _K_, heap maintenance costs at most _O(m log K)_ comparisons and _O(K)_ candidate storage. The owner index still visits every returned row for that owner, and each read also checks the resident map. This bound describes the heap. The wallet releases the selection snapshot before signing, then checks the signed transaction in a fresh tip-bound view. Submitting a payment performs its own verification. [SQLite query planning](https://www.sqlite.org/queryplanner.html).

## Fragmented wallets

Run `owner_balance_tests --selection-profile` from a configured build directory. The fixture creates two mature coinbase transactions in disposable regtest state. Each pays 127 one-unit outputs and a final 600-unit output to the same owner. Whichever transaction sorts first, the first 128 outpoints contain only 727 units. The wallet holds 1,454 units in all. Both measured payments use an explicit one-unit fee and are checked locally.

| Payment amount | Earlier outpoint prefix | Indexed selection |
| ---: | --- | --- |
| 99 | 100 inputs, 532,599 bytes, exact | 1 input, 5,482 bytes, 500 units change |
| 1,199 | Insufficient funds after 128 inputs | 2 inputs, 10,749 bytes, exact |

For the comparison, link the same profile object against the earlier core at `d9e9cac` and against the revised core. Rebuilding with fresh keys changes identifiers and witnesses. The output distribution, input counts and encoded lengths stay the same. The normal suite also checks every target from two through 81 on an eight-coin wallet against exhaustive subset enumeration.

On SQLite 3.54.1, a payment from an owner with one spendable output used one owner-index query plus three outpoint queries for the signed input and two prospective outputs. The owner query used 16 VM instructions on the small database and 16 or 17 after adding 4,096 outputs for another owner in the final suites. The coin queries recorded zero full-scan steps. These counters omit B-tree page reads, signature checks and elapsed latency. [SQLite statement counters](https://www.sqlite.org/c3ref/c_stmtstatus_counter.html).

## Growth under repeated self-payments

Run `chainstate_bench 1000` and `chainstate_bench 10000` in a Release build configured with `CUPID_BENCHMARKS=ON`. Both runs used one wallet, signed self-payments and durable regtest blocks. At 10,000 blocks all 2,475 submitted payments confirmed with one input each. The serialized blocks occupied 15,748,146 bytes. The ledger retained 8,687 UTXOs. Three cached opens, full verification and full reindex recovered the expected state. [Recorded samples](../benchmarks/indexed-wallet-2026-12-02.json).

The earlier 10,000-block run under the same workload policy used 6,720 input signatures, encoded 38,338,619 block bytes and retained 4,198 UTXOs. Consuming fewer inputs per payment left more outputs unspent. Total ingestion took 146.24 seconds in the new run and 104.67 seconds in the earlier one. The runs used different keys and software revisions under uncontrolled host load. They do not isolate the cost of scanning a heavily funded owner's range. Measuring that cost directly and comparing the extra space and write cost of an amount-ordered index remain open. [Earlier samples](../benchmarks/chainstate-10000-2026-12-02.json).
