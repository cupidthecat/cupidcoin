# Security policy

CupidCoin is under development. The current executable supports a local regression-test network only. Do not use it to hold or transfer anything of economic value. No release has completed an independent cryptographic or consensus security review.

## Reporting a vulnerability

Report suspected vulnerabilities privately through [GitHub's security advisory form](https://github.com/cupidthecat/cupidcoin/security/advisories/new). Include the affected revision, platform, reproduction steps, expected and actual behavior, and the impact you observed. Use synthetic keys and test data. Never send private keys, recovery material, passwords, or information about an unrelated system.

Please coordinate disclosure with the maintainers before publishing a reproducible vulnerability in consensus, wallet handling, or network validation. The project has no formal response-time guarantee or bug bounty. Maintainers should reproduce and assess reports, prepare a fix and regression test, and publish an advisory and affected-version information when appropriate.

## Threat model and release requirements

The [threat model](docs/threat-model.md) identifies assets, trust boundaries, enforced checks and outstanding resource limits. The [whitepaper](docs/whitepaper.pdf) describes the protocol and its assumptions; [research notes](docs/research.md) and the [validation record](docs/validation.md) distinguish design choices from tested properties. [Protocol changes](docs/protocol-changes.md) require explicit compatibility and activation analysis. Important attack surfaces include malicious blocks and transactions, fork selection, resource exhaustion, corrupted storage, password guessing, compromised signing hosts, and cryptographic implementation defects. Post-quantum signatures do not prevent these attacks or eliminate assumptions about honest mining work.

A public testnet requires distinct network identity, adversarial networking tests, operational resource limits, and recovery procedures. A production mainnet additionally requires independent security review, reproducible release artifacts, a documented upgrade process, and approval of launch parameters. Passing development tests does not satisfy those requirements on its own.
