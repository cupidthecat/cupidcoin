# Harness review before execution

The workload and diagnostic thresholds in PLAN.md are unchanged.

Review found that an escaped sampler exception or missing observations could
otherwise be mistaken for a zero-RSS result. Every monitor thread now records
unexpected exceptions and fails the trial. Positive RSS/high-water fields,
resource samples and both probe kinds spanning baseline and final idle are
required. The receiver must still be alive when observation ends. Sampling
gaps are retained in the report.

The twenty-minute whole-trial bound is also checked in the final pass decision,
including result collection. It is not only a timeout for individual commands.

Before any full reindex, the harness compares accepted records, branch root
commitments, selected coins and selected transaction IDs with the separately
populated complete reference. Every retained canonical body must match. The
existing authenticated collector then checks every promised tree before
removing unreachable garbage. Every remaining materialized node must match
the reference. This prevents the final full reindex from masking wrong live
derived state. The final complete archive comparison remains required.

Both receiver and reference use the same frozen CupidCoin implementation.
Separate population through normal block imports is not an independent
consensus implementation or external audit. Socket probes use a single
five-second deadline for the complete exchange, rather than resetting that
allowance for each partial read.
