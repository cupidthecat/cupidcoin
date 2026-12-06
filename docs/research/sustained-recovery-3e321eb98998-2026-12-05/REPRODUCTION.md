# Inspecting the corrected shipping evidence

This bundle is an unsigned record of a finite local regtest qualification for
source `3e321eb98998db10019da058881cd97ea0348ef8`. The signed subjects are the
four node/wallet packages identified in `candidate/verified-packages.json`.
Their saved bundles remain unchanged. This offline checker checks record
consistency and provenance hashes; it does not perform signature verification
or execute a blockchain client.

From this directory:

~~~sh
python3 verify_evidence.py
~~~

The output distinguishes consistent evidence from the recorded qualification
outcome. A failed workload can have internally consistent evidence. Review both
inner and supervisor results, every recorded failure, raw events and command
streams. The fixed two-second probe criterion uses complete probe duration.
RPC duration includes reference-ancestry validation; the header probe checks
its fixed page inside the request and its post-request interval is bookkeeping.

The scoped `.gitattributes` sets `* -text` and is included in the public
inventory. It preserves exact signed bundles and any retained CRLF text despite
the repository's broader LF rule. Final publication validation must run on
bytes read from the staged index and committed Git objects, not just the
pre-staging directory.

The initial source bookkeeping record used epoch `1796551493` after a
PowerShell date conversion lost its UTC interpretation. The explicit retained
correction sets `1796533493` from the authoritative Git timestamp before package
binding. It preserves the original record and both identities. The source
revision/tree were unchanged, and package workflows obtain the Git epoch
independently. This correction is separate from the unexplained run clock
differences below.

The original run used the exact archived Linux x86-64 package, frozen controls
and execution specification. It generated fresh isolated signed regtest history.
It did not reuse the focused profile's stopped snapshot. Three planned
300-second active windows, sixty signed active payments and nine repairs are
workload expectations, not substitutes for observed completion. The initial
510/511 reorganization, restored bodies and retained state proofs are recorded
before shutdown, collection and final full replay.

Canonical historical controls are represented by their original hashes.
Public copies replace identified local paths and hostname and remove the fixed
disposable password literal. The original/public bindings and replacement
counts are in `provenance.json` and the compressed command member inventory.
The normalized copies are inspection material: embedded original hashes and
paths make them unsuitable for direct unchanged execution. No portable workload
adapter is included.

An independently arranged reproduction needs the exact package archive and its
unchanged bundle, verified for the expected source, signing workflow and hosted
runner policy. It must supply fresh disposable regtest paths and document its
control/path rebinding without changing the workload, deadlines or cleanup
criteria. A fresh fixture is expected to have different keys, signatures,
block identities and archive hashes. Never describe it as the original bytes
or infer a general speed ratio from one run.

Both UTC and monotonic endpoints/elapsed series are retained without adjustment.
The checker reports their difference without assigning a cause. Preparation,
active windows, final verification and whole-run intervals remain distinct.

The reference node uses the same implementation and operator. These records
do not establish independent consensus, security review, independent rebuilds,
WAN/IPv6 or indefinite operation. The previous failed shipping qualification
and both earlier Debug attempts remain in the historical report. No mainnet
approval follows from an offline evidence check or a local qualification pass.

