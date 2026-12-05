# Deterministic wallet selection and recovery

The regtest vault authenticates its root and receive/change counters in the same
encrypted payload. Selection opens one snapshot, publishes a fresh change
counter before preparing a request, and streams issued owner commitments in
pages of at most 128. The Node applies the existing explicit-fee candidate
ordering across every page, including maturity and pending reservations. It
retains at most the transaction input limit of 128 candidate coins. Selection
does not reserve inputs.

The prepared request identifies its independently reserved change address and
the distinct input owner locators. These public locators are hints, not trusted
authorization: signing authenticates the parent transaction IDs and previous
outputs, compares the reviewed transaction ID, recipient, amount and fee,
checks the exact change owner against its issued index, and derives the selected
keys against their expected owner commitments. The locators must cover precisely
the input owner set. An offline signer without locators can find the matching
owners by scanning the issued public pages. Only the selected signing keys and
the designated change key are retained.

## Derivation and disclosure

[RFC 5869](https://www.rfc-editor.org/rfc/rfc5869.html), especially sections 2
and 3.2, specifies HKDF and explains how its context field separates uses of
keying material. CupidCoin's experimental profile already binds the network,
signature scheme, account, purpose and index in its fixed-width HKDF context.
This slice preserves that format and the existing seed derivation.

[FIPS 204](https://csrc.nist.gov/pubs/fips/204/final), sections 5.1 and 6.1,
specifies ML-DSA key generation, including the internal function that maps a
32-byte seed to a key pair. It does not define an extended public key or a
hierarchical public derivation algorithm. CupidCoin derives private child seeds
using HKDF and invokes the key provider to compute the public commitments.
Enumerating public commitments therefore still requires an unlocked root and
transient private key generation. It does not expose seeds or expanded secret
keys in owner pages. This experimental use of deterministic seeds does not
establish a validated FIPS cryptographic module or production approval.

## Discovery bounds

[BIP 44](https://github.com/bitcoin/bips/blob/master/bip-0044.mediawiki) uses
transaction history and a gap limit of 20 consecutive unused external
addresses. Its discovery procedure depends on wallet issuance conventions and
BIP 32 public derivation. A zero balance does not imply an unused address.
CupidCoin does not have those conventions or a public derivation scheme, and
an arbitrary unused gap gives no evidence that later indices were unused.

Recovery takes explicit exclusive bounds for both account-zero branches. For
each bounded owner page it scans all verified selected block bodies, including
outputs subsequently spent. It queries the current UTXO index through the
checked watch interface, which compares its returned rows and completeness
against the resident selected ledger. A scan returns the selected tip, bounds,
authenticated starting counters and the highest observed indices plus one.
Callbacks report per-address first confirmed receipt height and confirmed and
next-block mature balances. A successful scan covers only the requested ranges
at that tip. A tip change invalidates the result; a caller must discard partial
results after any failure and rescan following a reorganization. Unconfirmed
receipts and addresses seen only on disconnected branches are outside this
confirmed-history scan. Recovery assumes the Node has a valid selected chain.
Local body and row checks detect discrepancies against the loaded index and
ledger; they are not an independent full-chain validation. Reindex and verify
the chain if the whole storage database may have been maliciously rewritten.

An older backup can discover historically funded addresses beyond its saved
counters, including ones with no current UTXOs. Never-funded addresses leave no
chain evidence; neither a seed nor a scan can determine whether an invoice was
issued for such an address. Recovering safe issuance therefore still requires
independently authenticated upper bounds (or a conservative range known to
contain the prior issuance). The scanner never lowers or advances counters
automatically. The caller may use the existing authenticated, monotone
`advance_recovery` operation after establishing safe bounds. The old
`begin_spend` and `resume_spend` compatibility APIs still expose a 256-owner
session and should not be used for large-wallet payments.

## CLI integration

The existing `hd-send`, `hd-create-payment`, `hd-prepare-payment` and
`hd-sign-payment` commands use the bounded paths. Public preparation accepts
positional addresses or `--owners-file FILE` with one address per line.
The existing version-three payment request format and reviewed transaction
ID checks are unchanged. Direct signed-file preparation validates the
transaction against the current selected coin snapshot before publication.

`hd-recovery-scan FILE RECEIVE CHANGE [TIP]` prints JSON lines for each
completed owner page, then a terminal summary. The explicit ranges start at
index zero and end before the respective supplied counts. No successful
summary is printed on a scan failure. The existing
`hd-advance-recovery FILE RECEIVE CHANGE` command is a separate operation
for recording independently established conservative issuance bounds.

`hd-recovery-scan-rpc FILE RECEIVE CHANGE [TIP]` uses the same output and
recovery rules while the node owns its directory. Set `--datadir` to the
running node's directory and use the same test profile. The process that
runs the command opens the vault and sends public owner commitments to
the [authenticated local socket](local-rpc.md). Each receipt request
reads at most 16 selected bodies. The next request names the same
selected tip, so a scan cannot combine results from different chains.
Discard streamed pages if the command exits without a successful summary.

## Remaining work

The optional [persistent public history cache](persistent-wallet-history.md)
provides indexed first-receipt discovery through the reusable
`TestHdWallet::scan_recovery_indexed` API and the opt-in
`hd-recovery-scan-indexed` command on both test networks. Each initial index
open verifies the full selected source; private-test recovery preserves
issuance suspension. The direct recovery path remains available.
Preparing a payment derives public owner commitments linearly across
the issued range, then locates the selected owners in a second bounded pass.
With supplied locators, signing derives only the distinct input keys and
change key. Direct and RPC recovery scan selected block bodies once per owner page and
may revisit UTXO rows on continuation. Memory is bounded by owner, UTXO and
transaction page limits, but runtime increases with both chain length and
requested owner count. A future persistent derivation owner index should bind
coverage to the vault root and counters and bind historical results to a
selected tip. Missing rows, stale snapshots and unauthenticated locators must
never establish completeness or authorize a signature.
