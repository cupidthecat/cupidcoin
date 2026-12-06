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

## Attempt 2 correction

The first workload attempt is preserved unchanged in the parent evidence
directory. It never reached a recovery window. Its 1,225 commands and five
setup services exited successfully. The original failing process status was
not captured, so the exact Linux exit state in that event remains unknown.

The separate controlled reproduction confirms a bug in the diagnostic's
assumption: `Popen.poll()` can return `None` while another thread owns Python's
waitpid lock, even when the child is a zombie with no RSS fields.

Attempt 2 records command-spawn PIDs and raw missing-memory status. The
watchdog first enforces every RSS or high-water value it observed, including
partial snapshots. A missing snapshot gets one public `wait(timeout=0.1)`.
Only confirmed termination resolves the sample; a process that remains running
retains its second status and fails. Command and service exit checks continue
to reject failed operations and early service termination. Live receiver and
reference sampling remains strict.

The frozen workload, binary identities, service limits, operation deadlines
and supervisory deadline are unchanged. This is a new numbered attempt, not
a replacement for the first failure.
