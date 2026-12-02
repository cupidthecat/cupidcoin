# Who pays for mining as the subsidy falls?

The project owner asked to keep a fixed lifetime supply and a permanent subsidy open for study. The public proposals share a 50-coin initial reward, a 210,000-block halving interval, eight decimal places and an empty genesis for accounting purposes. None of these values has launch approval.

## Two sources of miner revenue

Fees transfer existing coins from spenders to miners. Issuance pays miners by increasing supply, reducing the percentage held by an owner whose balance stays fixed. A cap bounds the cumulative issuance. A positive floor bounds the coin subsidy **per accepted block** from below when the miner claims it. Revenue available to purchase equipment or electricity also depends on the exchange value of the coins, operating costs and orphaned work. A retarget changes the work needed for future blocks. It cannot purchase honest hashpower.

Huberman, Leshno and Moallemi model miners earning fees from users who value priority in a congested queue. Carlsten and colleagues study a different question, how fluctuating fee rewards can change the incentive to extend the current tip. A fee market can produce revenue while still leaving occasional blocks much more profitable to replace. Both studies analyze Bitcoin under stated behavioral assumptions. No CupidCoin fee market or mining-cost distribution has yet been observed. [Huberman et al., Review of Economic Studies](https://doi.org/10.1093/restud/rdab014), [Carlsten et al., ACM CCS 2016](https://www.cs.princeton.edu/~arvindn/publications/mining_CCS.pdf).

Monero provides an operating example of a permanent per-block subsidy. Its parameters describe its own network. Here the illustrative floor is 0.10 CupidCoin per block, chosen to expose the arithmetic. The comparison holds payment counts and the gross reward target fixed. [Monero technical specification](https://docs.getmonero.org/technical-specs/).

## Issuance and fee sensitivity

With all subsidies claimed, the capped proposal issues at most 20,999,949.97690000 coins. Core first returns zero at height 6,930,000 for this interval. The alternative pays the greater of the scheduled amount and 0.10 coins at each positive height. The floor first binds at height 1,890,000. Cumulative issuance first exceeds 21 million at height 2,300,656. Exactly 52,560 accepted blocks at the floor add 5,256 coins, the modeled total for 365 days at 600 seconds per block. Actual block arrivals and underclaims would change these totals.

For a chosen gross reward of one coin, the table gives the smallest equal fee per payment that meets that reward after the capped subsidy reaches zero. The gross reward is a sensitivity input. Its economic adequacy is unknown. Each payment has one ML-DSA-65 input and two outputs. Core measures 5,486 bytes per framed payment and 239 bytes for the header and framed one-output coinbase together. Under the current limits the 512-signature cap binds before the byte cap for these payments.

| Payments per block | Block bytes | Fee per payment, capped | Fee per payment, 0.10 floor |
| ---: | ---: | ---: | ---: |
| 16 | 88,015 | 0.06250000 | 0.05625000 |
| 128 | 702,447 | 0.00781250 | 0.00703125 |
| 512 | 2,809,071 | 0.00195313 | 0.00175782 |

If no users pay fees, the capped schedule eventually yields zero revenue from an otherwise empty block. At the illustrative floor a miner could claim 0.10 coins. The table assumes all listed payments arrive and pay the calculated fee. It cannot establish demand at that fee, the number of independently controlled miners, profitability, or a cost to reorganize the chain.

The existing 21-million-coin range limit applies to individual values and several sums, including wallet balances and transaction totals. A tail proposal needs explicit range and aggregate-accounting rules for long histories, compatibility tests and a migration decision before activation. Fitting one new subsidy into the current amount type addresses only the per-block calculation.

## Reproduction

Configure with `-DCUPID_BENCHMARKS=ON`, then run the commands below in a Linux build environment. The C++ tool calls the existing subsidy function at both ends of each era and sizes the fixtures with the block and transaction encoders. The Python test checks the output against independent integer arithmetic and the saved receipt.

```sh
cmake --build build --target issuance_study
build/issuance_study > build/issuance-proposal.txt
cmp build/issuance-proposal.txt docs/benchmarks/issuance-proposal.txt
python3 contrib/miner-budget.py build/issuance-proposal.txt
ctest --test-dir build -R '^issuance_study$' --output-on-failure
```

## How uneven fees change the reward

The [historical inputs](../benchmarks/bitcoin-fee-windows/blocks.csv) contain 432 Bitcoin blocks. The first two windows contain the 144 blocks immediately before and the first 144 blocks from the subsidy halving at height 840,000 on April 20, 2024. A third window starts exactly 10,000 blocks later, on June 29. Each window measures 144 accepted blocks, so their wall-clock durations differ. Choosing the halving as a boundary makes the comparison reproducible and concentrates two windows around one event. Estimating a general fee distribution or a causal halving effect would require a different sampling design. [Block 840,000](https://mempool.space/block/840000) · [Block 850,000](https://mempool.space/block/850000).

For a window of length $n$ with observed fees $f_i$ in satoshis, assign the hypothetical fee $F_i=a n f_i / \sum_j f_j$ in CupidCoin. This preserves the relative fees within each window and fixes their mean at the chosen $a$. Compare the capped candidate after its last subsidy, with reward $F_i$, to the floor candidate at its terminal rate, with reward $F_i+0.10$. Both assume full claims, the same accepted blocks and the same fee demand. The floor adds 14.4 coins of issuance over each window. The model uses exact rational amounts and rounds only for display. It assumes no exchange rate between Bitcoin and CupidCoin.

| Bitcoin heights | Observed BTC fees across 144 blocks | Zero-fee blocks | Share of fees in the richest 15 | 10th-percentile reward, cap / floor, at mean fees of 0.10 coins |
| --- | ---: | ---: | ---: | ---: |
| 839,856–839,999 | 113.09057530 | 2 | 19.23% | 0.04635672 / 0.14635672 |
| 840,000–840,143 | 1,299.95864887 | 0 | 25.27% | 0.03088271 / 0.13088271 |
| 850,000–850,143 | 15.01043153 | 1 | 17.54% | 0.07261972 / 0.17261972 |

The percentile uses the 15th observation in increasing order. At mean fees of one coin per block, 42 capped rewards in the post-halving sample fall strictly below half their own mean. With the 0.10-coin floor, 36 rewards fall below half the higher mean. The later window has one such block under either rule. A constant subsidy does not change the absolute difference between any two block rewards. It reduces their variation relative to the mean by increasing what miners receive, with the additional amount paid through issuance. The [full results](../benchmarks/bitcoin-fee-windows/summary.txt) include mean fees of 0.01, 0.10 and 1.00 coins.

### What was verified

Mempool's API supplied the 80-byte headers, fee totals, claimed rewards and transaction counts. Each window links to an end hash checked through Blockstream's Esplora service. The offline verifier hashes every header, checks its encoded proof-of-work target and matches parent hashes across adjacent heights, including the halving boundary. All 432 reported payouts equal the Bitcoin subsidy for that height plus the reported fees. Bitcoin Core specifies the halving arithmetic. This local check does not revalidate Bitcoin's difficulty history back to genesis. [Mempool API](https://mempool.space/docs/api/rest) · [Esplora API](https://github.com/Blockstream/esplora/blob/master/API.md) · [Bitcoin Core validation](https://github.com/bitcoin/bitcoin/blob/f0de87f040621468b956f01f526a43a010310501/src/validation.cpp).

For each window the verifier also checks the first, last, smallest-fee and largest-fee blocks, choosing the earliest height on a tie. Overlap leaves 11 distinct [coinbase receipts](../benchmarks/bitcoin-fee-windows/coinbases.json). It reconstructs each transaction ID without witness data, checks the encoded height and output sum, and verifies the position-zero Merkle path against the header. These samples independently corroborate the claimed payouts. The remaining per-block fees come from the indexed data source. Auditing all input values and any unclaimed fees would require additional historical UTXO data.

Run `python3 contrib/fee_variability.py` for the offline report. To acquire and verify the archived fields again, run `python3 contrib/fee_variability.py --fetch build/new-fee-observations` with a fresh output directory. The tests also modify the recorded headers, amounts and proofs to check the verifier's rejection paths.

Mining costs, voluntary miner exit, stale blocks, pool payouts and changes in payment demand remain unmeasured for CupidCoin. These observations quantify the reward distribution under explicit assumptions. Choosing between bounded issuance and ongoing dilution still requires project-owner approval.
