# Release configuration review notes

The executed controls derive from frozen Debug attempt 2. The only fixture
logic change is the active-window call:

```python
signed_batch(reference, wallets[0], owners[0], owners[1], ...)
```

This uses the funded A wallet to pay B. Setup calls are untouched. The reference
service still mines rewards to B. Payment values, fees, counts, block batches,
recovery cases, probe cadence and all limits are unchanged.

The executable directory and expected hashes now identify the retained signed
Linux x86_64 Release package. Build provenance comes from the checked package
identity and the packaging source's explicit Release setting. The harness no
longer reads the Debug tree's CMake cache. Other changes label the configuration,
use a separate disposable evidence destination, preserve prior control hashes
and link the independent funding proof. The supervisor changes only its result
labels; its process-group and deadline behavior is unchanged.

The initial Debug sampler failure, the two later Debug latency failures and
the underfunded payment rejection remain in the original evidence. This run
does not overwrite them. It is a newly reviewed configuration, not a silent
retry or a relaxed acceptance threshold.

No production source, existing evidence, GitHub state or external service was
modified. The reviewer must accept the frozen controls and the root agent must
authorize launch before execution.
