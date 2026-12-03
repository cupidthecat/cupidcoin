# Economical payment selection and UTXO assessment

Bitcoin Core's [coin selection implementation](https://doxygen.bitcoincore.org/coinselection_8cpp_source.html) groups inputs by effective value and compares the cost of creating change with the cost of spending it later. Its bounded branch-and-bound search seeks a combination whose surplus fits within the cost of change, and its waste metric considers the opportunity cost of spending an input at today's rate rather than a long-term rate. Bitcoin Core's [dust policy](https://github.com/bitcoin/bitcoin/blob/master/src/policy/policy.cpp) estimates the serialized output size plus the input needed to spend that output at a designated relay rate. It distinguishes this policy from consensus validity. CupidCoin has no witness discount and a different signature and transaction format. Its wallet adapts these ideas without adopting Bitcoin Core's relay thresholds, rate constants, or source code.

## Explicit policy

The existing absolute-fee and exact-rate payment commands remain unchanged. The new economical mode takes the following independently chosen policy fields:

| Field | Unit and meaning |
| --- | --- |
| RATE | Current atomic units per 1,000 signed framed bytes. |
| FUTURE_RATE | Assumed future rate in the same units, used to model UTXO and change costs. |
| MAX_FEE | Maximum total fee, in decimal coins at the CLI and atomic units internally. |
| MAX_EXCESS | Maximum extra fee in a no-change transaction, in decimal coins at the CLI. Set zero for an exact fee. |
| MAX_INPUTS | Maximum selected inputs, 1 through 128. |
| MODE | `spend` minimizes modeled current plus change cost; `consolidate` explicitly prefers spending more economic inputs when future rates are higher. |

Neither rate is selected automatically from historical fee observations or confirmation-target estimates. Both are caller assumptions. Rates must allow a valid fee quote for the maximum permitted two-output shape, the total fee cap must fit the money range, and the excess cap cannot exceed the total fee cap. Consolidation requires the future rate to exceed the current rate.

A version-one signed ML-DSA-65 input occupies 5,325 bytes, including the public key and signature. An output occupies 58 bytes and the transaction's fixed framed overhead is 45 bytes. For a given rate and size the fee is rounded upward to whole atomic units. At rate 1,000 the marginal current input fee is 5,325 units. With future rate 2,000 the marginal future input fee is 10,650 units and the modeled dust threshold is 10,766 units.

The selector excludes coins whose value is less than or equal to their marginal current input fee. Their effective value cannot increase the payment budget. It also excludes immature and reserved confirmed coins. The dust threshold is the rounded future rate times the combined input and output sizes. Recipient amounts below this threshold are refused by this opt-in wallet policy; consensus and the original wallet modes are unaffected. Change must be at least the dust threshold and strictly greater than its future marginal input fee, hence at least one unit even at zero rates. A small UTXO that is dust under a higher future rate can still be economically spent now if the current marginal input fee is lower than its value. The model is marginal: spending a lone coin later also incurs fixed overhead and any new output cost.

For each candidate set of inputs, compute the actual rounded fee for each possible shape:

- With change, the fee must exactly equal the signed two-output quote, the resulting change must be viable, and the total fee must be within the explicit cap.
- Without change, the entire excess above the independently specified recipient amount is the actual fee. It must cover the signed one-output quote, fit the total fee cap, and exceed the quote by no more than both MAX_EXCESS and the modeled cost of creating change now and spending its input later. The extra amount is disclosed separately in the review. A zero excess cap requires the exact quoted fee.

No shape creates a zero-valued change output. If the selected amounts cannot satisfy either shape under the policy, the wallet refuses the payment. It does not increase the fee, alter the recipient amount, create dust, or replace an existing payment without authorization.

## Search and consolidation

Selection runs at one selected tip over the complete owner stream. Retained candidates are unique outpoints. Each eligible single input is considered while scanning. Three bounded rankings retain up to 128 coins each: highest value, lowest positive-effective-value, and closest value to the payment amount. The union contains at most 384 coins, regardless of the number of wallet owners or ledger rows. Page order and repeated owner pages do not change retained outpoints or permit double-counting.

The selector tries large-first and small-first prefixes, every distinct pair in the retained union (at most 73,536), and a deterministic depth-first include/exclude search limited to 32,768 visited nodes. It prunes a branch whose remaining value cannot cover the payment amount. No proposal may use more than the caller's input limit or parent-block budget. The scan and search check the existing cooperative work deadline; row and parent read budgets still apply. A deadline or exhausted external work budget rejects the operation. Reaching the internal subset search bound may leave a valid earlier candidate. Selection is not exhaustive over all possible subsets, and cannot guarantee the globally minimum fee or find every feasible payment. It does not return an invalid or partially checked payment when the search misses a feasible subset.

For a candidate, ordinary spend scores the actual present fee plus the modeled future marginal cost of a change input if change exists. Consolidation mode additionally subtracts the future marginal input cost for each spent input, favoring the use of existing economic coins at a cheaper current rate. Both modes use the same exact fee bounds and shape rules. Score ties prefer a lower absolute fee, fewer inputs, smaller change, and canonical outpoint order. The eventual request orders inputs by outpoint, independently of candidate search order. This is a simple waste model, not a privacy-preserving coin selection algorithm or a forecast of future fees. Combining owners may reveal their common control.

An ordinary spend can find an exact two-input match that a largest-prefix selector misses. For example, at current rate 1,000 and future rate 2,000, a 30,000-unit payment has a two-input one-output fee of 10,753 units. Coins of 23,000 and 17,753 units match exactly, even when larger coins of 36,000 and 25,000 units also exist. The old exact-rate mode may select one 36,000-unit input and create 514 units of change; the economical mode refuses that dust change and finds the exact pair. If the operator explicitly allows a small no-change excess, it can instead consider an economical changeless alternative.

The consolidation mode is an opt-in preference within a requested payment, including a self-payment to an independently issued receiving address. It can consume small positive-effective-value UTXOs while fees are low, subject to the input and absolute fee caps. It is not an automatic sweep, coin freeze, exact outpoint coin-control interface, or replacement-by-fee mechanism. It never selects immature or pending-reserved inputs, and the same signing and submission rules apply.

## Review and inspection

All commands take the selected test network and, where applicable, the existing data directory or encrypted HD vault options. In the following commands POLICY stands for the six fields above.

```text
hd-prepare-payment-policy CHANGE RECIPIENT AMOUNT POLICY REQUEST --owners-file FILE
rpc-hd-prepare-batches-policy TIP CHANGE RECIPIENT AMOUNT POLICY REQUEST --owners-file FILE
hd-prepare-vault-policy VAULT RECIPIENT AMOUNT POLICY REQUEST
inspect-payment-policy REQUEST POLICY
wallet-fee-costs RATE FUTURE_RATE
watch-utxos-economical RATE FUTURE_RATE [--cursor TOKEN] COUNT ADDRESS...
rpc-watch-utxos-economical RATE FUTURE_RATE [--cursor TOKEN] COUNT ADDRESS...
```

Public preparation supports positional owners as well as a file of one address per line. Direct vault preparation durably reserves the next change index before selection; unsuccessful or declined review cannot reuse that index. RPC uses the finite owner manifest and mandatory selected tip, and sends no private key or passphrase. The request format is unchanged. The policy is not embedded in the request, so retain it independently and use it again for offline inspection. The review displays the actual fee, base quote, excess, fee caps, signed framed size, input limit, change threshold and exact transaction ID, as well as the authenticated parent outputs. If an excess is present, do not sign using the base quote in place of the actual reviewed fee.

The RPC client independently checks the policy and exact recipient, amount, designated change and input owner set using the authenticated parent contents. It cannot prove that the server selected the lowest-waste combination or that the parents are on the selected chain. The existing signer requires the independently established recipient, amount, actual absolute fee, exact ID, and authorized change index. The node independently validates the signed payment at submission. An unsigned request neither proves spendability nor reserves UTXOs.

The Qt Pay view offers Economical selection with a separate policy dialog and a pre-signing confirmation of the exact fee, including any excess, the caps, the modeled minimum change and the selected authenticated input list. The default excess cap is zero. Declining consumes only the already reserved change index; no signature, export or submission occurs. The normal exact-rate and fixed-fee paths remain available. The existing submission record retains the signed transaction and exact fee on restart, not the transient policy or UTXO assessment.

Read-only UTXO assessment computes each displayed output's effective value (zero if the marginal fee consumes the value), future dust status, economic status now and eligibility according to its current maturity and reservation state. It does not select coins or modify the wallet. Direct and RPC watch commands use the same bounded public UTXO page and compute economics locally, with the existing cursor and tip checks. The Qt UTXO view accepts explicit current/future rates and shows the classification on its current scope, including watch-only and selected issued pages. These views are inspection, not a complete large-vault inventory or signing authorization.

## Validation

The regression fixtures use real signed transactions, separate owners, a 300-address HD vault, a 1,024-owner RPC manifest, and 512 confirmed coins to exercise candidate retention. They cover exact subset matches, dust thresholds, no-change excess refusal and explicit caps, zero-rate policy, insufficient fee or input budgets, duplicate owner pages, parent body limits, deadlines, reserved inputs, economically motivated consolidation, offline signature verification, malformed parent and foreign-change replies, malicious policy violations, and Qt decline before signing. Existing rate preparation, confirmation estimation and offline-signing behavior remain separately tested. These are controlled test-network fixtures; the future fee assumption, privacy tradeoffs, search budget, and latency under large production workloads still require evaluation.
