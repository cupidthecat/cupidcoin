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

The next inputs needed to distinguish the policies are distributions of block fees and mining costs, sensitivity to voluntary miner exit, and the effect of competing branches on realized rewards. Even with these measurements, the choice between bounded issuance and ongoing dilution belongs to the project owner before launch.
