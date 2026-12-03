# Offline regtest payment signing

[BIP 174](https://github.com/bitcoin/bips/blob/master/bip-0174.mediawiki), assigned July 12, 2017, separates transaction preparation from signing. It also discusses change detection and misleading previous-output amounts. CupidCoin does not use Bitcoin's transaction, script or derivation format. Its v1 signing transcript already includes the complete unsigned transaction, input position and every previous output in input order. A signature made using any false previous-output value cannot validate against the actual ledger, assuming the signature and commitment constructions hold.

## Request format

The local request format is restricted to the existing regtest single-owner payment policy. Integers are little endian, following the transaction codec. The file contains the four ASCII bytes `CPRQ`, a `u32` format version of 1, a `u32` transaction length, a canonical transaction with empty public-key and signature fields, a `u32` previous-output count, and one `(u64 amount, u16 scheme, 48-byte owner)` per input. There are at most 128 inputs and one or two outputs. The maximum encoded request is 15,789 bytes; the decoder rejects files above 16,384 bytes before parsing. All counts, lengths and the absence of trailing data are checked. No network message accepts this format.

The connected node selects mature confirmed inputs for the sender's public owner commitment, excluding inputs reserved in its mempool. It uses the same selection function as the existing signed payment command. No key or wallet directory is needed. Preparation does not reserve those inputs or promise that they remain available.

The offline signer checks the network, version, empty witnesses, final sequence values, zero lock and coinbase fields, distinct input outpoints, supported output schemes and bounded sums. All claimed inputs must have the same owner, which must match the unlocked encrypted wallet. The first output must match the independently supplied recipient and amount; any second output must return to that owner. The difference between the claimed input sum and output sum must equal the independently supplied fee. The signer then uses the existing ML-DSA transcript and writes a normal transaction without replacing an existing destination file. It does not open node storage.

## Trust boundaries

A dishonest preparing node can invent inputs or supply wrong amounts. The signer does not possess a proof of inclusion, maturity or unspent status. Since each signature commits to the actual previous-output values used during consensus verification, a false claim causes independent validation to fail even if the dishonest node preserves the displayed total. A prepared payment can also become stale after another spend or reorganization. Only a successful online admission establishes that the transaction is presently acceptable to that node.

The offline operator must obtain the intended recipient and exact amounts independently of the machine preparing the request. The format restricts all change to the signing owner and cannot authorize an extra third output. A request exposes public transaction details, including coin selection, to anyone who obtains it. It is not encrypted. Moving files between machines also requires a trustworthy transfer method and an uncompromised signing device.

This feature is limited to disposable regtest keys. It does not add a multisignature protocol, hardware-wallet support, transaction reservations, public-network parameters or a production recovery scheme. Independent review remains necessary before the format can be used for real funds.

## Validation

On December 3, 2026, GCC 13.3 Debug and Clang 18.1 Debug with ASan/UBSan each passed `codec`, `node`, `cli`, `owner_balance`, `wallet_history`, `wallet_cli` and `offline_payment`. The new suite reports 64 checks. It funds the wallet's public owner on a separate disposable regtest node, prepares a two-input payment, signs with damaged local chainstate, submits the signed bytes and confirms the exact recipient balance. It also changes individual claimed input values while preserving the total; independent admission rejects those signatures. Tests reject wrong passwords, foreign keys, changed payment intent, invalid package encodings and attempts to overwrite existing output files. The codec fuzzer completed 20,000 runs including a valid request seed. These are internal development checks, not an independent security audit.
