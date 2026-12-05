# Testnet package switch under systemd

On December 5, 2026, the testnet seed host rehearsed a package switch and
rollback from Linux preview 2 to revision
`128765efc1218dabc8435477c0862f4054278af2`. A disposable systemd unit ran
on the same x86-64 host, with a fresh copy of the public `testnet-v1`
chain. [Earlier package rehearsal](testnet-package-rehearsal-2026-12-04.md)

## Candidate packages

The candidate passed GCC, GCC ARM64 and Clang sanitizer testing on the same
source revision. [Core validation run](https://github.com/cupidthecat/cupidcoin/actions/runs/47483375319)

The native Linux and Ubuntu wallet workflows built each architecture on
its native runner and reproduced the package from two build paths. The
Ubuntu jobs installed and launched both wallet packages. GitHub
attestation verification checked each downloaded package against the
full source revision, the default branch, the expected signer workflow
and a hosted runner. [Linux package run](https://github.com/cupidthecat/cupidcoin/actions/runs/47483481112)
[Ubuntu wallet run](https://github.com/cupidthecat/cupidcoin/actions/runs/47483485457)

| Package | SHA-256 |
| --- | --- |
| Linux x86-64 archive | `5d7eeb4f5a8f341dc9d21a9edfd28ace2e7490b4373e9bdadf3f176c24e76bf6` |
| Linux ARM64 archive | `31fcef217d2b238420a6020ce85f764dd0d6878168a7d93044e3b2e2690772d5` |
| Ubuntu amd64 wallet | `7224f05e33d2375aa5392cd66e354bd5bd817cca51f1ae5572d83483436991fd` |
| Ubuntu arm64 wallet | `b9626495ba8bc07c91c1db800981e1cfc11bcc918e8dd8a3c40c1cdd94dece39` |

The downloaded native x86-64 archive reproduced the hosted binary
digests, genesis identities and ELF dependency inventory. Its regtest
archive checks covered export, resident and disk replay, restoration,
and recovery of a body against a verified checksum. The CLI binaries
extracted from the amd64 wallet package passed the saved-payment
regression on a pruned indexed node.

## Switch and rollback

The old executable synchronized a fresh directory from the public seed.
The test launched separate transient units for the old package, the
candidate and the rollback. Each ran as `cupidcoin-testnet` with the
seed's 512 MiB memory ceiling and 256-file limit. The units used private
network namespaces with IPv4 and IPv6 loopback listeners. A fresh client
entered each namespace to synchronize and ran full verification in a
separate process. [systemd transient service documentation](https://www.freedesktop.org/software/systemd/man/latest/systemd.service.html)

After stopping the old unit, the test copied its complete state and made
two verification clones. The old and new executables both verified the
same state and both clones kept schema version 2. The test switched the
package in the disposable installation, started the candidate, and
sampled it five times over two minutes. Its PID and executable digest
matched throughout. It reported zero restarts and 1,646,592 bytes of
cgroup memory at each sample.

For rollback, the test stopped the candidate and retained its state and
installation. It restored the saved state and the old installation,
started a third transient unit, and verified the restored directory again
after a clean stop. All six loopback probes, the two stopped clones and
the final restored directory agreed at height 14 with 15 UTXOs, no
pending transactions and the following tip.

```text
00022698ad5379c692e265189b438731abefd73c380916be2b8be305a4b46aead1e9599c222f9808c6d5671ff396060e
```

The public seed served requests alongside the rehearsal. Its PID,
preview-2 executable digest and zero reported restarts matched at the
beginning and end. The packaged base unit also matched the installed
base unit byte for byte. [Seed upgrade and rollback procedure](../deployment/testnet-v1-linux.md#upgrade-an-existing-seed-and-retain-a-rollback-point)

## Public testnet observations

The attested x86-64 candidate independently synchronized the seed and
Ohio peers over IPv4 from WSL. On the seed host, a fresh client using the
same candidate synchronized the Ohio peer over public IPv6. All three
completed full verification at the same height and tip. These observations
cover the package, a disposable systemd rollback and the observed routes.
Sustained operation by independent testnet operators and the approved
public seed maintenance window remain open. [Testnet milestone](https://github.com/cupidthecat/cupidcoin/issues/7)
