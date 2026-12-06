# Pre-execution review corrections

The first complete harness was reviewed before any workload ran. Its SHA-256 was
`853cb90be1cc46007c5fa9a41713968a6c8c8a20224925ab105b9f9626074db4`.
The workload, diagnostic thresholds and acceptance scope did not change.

- Process status can lose RSS fields between a liveness check and read when a
  short command exits. Recheck and reap that process before accepting missing
  statistics as an error.
- Enforce observed high-water RSS as well as current RSS for the receiver,
  reference and other supervised children.
- Terminate and reap a command if an exception occurs after spawn but before
  its normal communication/timeout path. Preserve its output.
- Use operation deadlines from the phase start. Initial winning recovery
  includes provider startup, body checks and live-state comparison. A growth
  deadline includes signing, mining and convergence. A final successful reply
  after its deadline cannot pass.
- A cold-offer transport exception fails the run. Protocol rejection while
  parent state is omitted remains an expected retry outcome.
- Join the in-process watchdog before closing its event stream. Run the entire
  harness under `supervise_extended_recovery.py`, which retains an independent
  deadline through cleanup and evidence copying. Its fresh process group
  contains only this trial's children. A deadline sends SIGTERM, then SIGKILL
  after a ten-second cleanup allowance; timeout always fails.
- Retain request duration separately from reference-validation duration.
  The two-second diagnostic still applies to the complete probe, including
  local CLI and validation overhead.
- Always stop and join every monitor before closing its event stream, including
  when a monitor failure has already signalled stop. Keep cleanup separate from
  the checks that establish a successful cycle.

Use the supervisory result together with the inner result. An inner partial
result cannot turn a supervision timeout or leftover process into a pass.
No production source or earlier evidence was changed.
