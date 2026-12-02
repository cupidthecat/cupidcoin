# Protocol change process

This process governs proposals during development. No public network activation mechanism is implemented. The current executable supports the fixed regtest profile, and publishing code does not approve permanent launch parameters.

## Proposal record

Open a GitHub issue before implementing a change that affects accepted transactions or blocks, monetary rules, network identity, signing transcripts, spending policies or cryptographic migration. Link it to the relevant parent requirement in the [roadmap](roadmap.md). A CupidCoin Improvement Proposal should contain:

- The problem and the affected protocol version or network.
- Exact encodings, constants, equations and state transitions, including invalid cases.
- Primary references, evaluated alternatives, assumptions and unresolved questions.
- Compatibility with old nodes, wallets, stored data and existing funds.
- Resource costs and measurements on named hardware and builds.
- Independent test vectors, adversarial cases and reproducible commands.
- Proposed activation and rollback behavior, and the decisions requiring owner approval.

Store an accepted proposal in `docs/proposals/` using its GitHub issue number. Preserve superseded decisions with a link to their replacement. A proposal may be drafted, under review, accepted for implementation, implemented on a named test profile, or withdrawn. These are development statuses, not claims of network-wide agreement.

## Review and implementation

Keep consensus rules separate from node policy. A relay fee or cache-size change can affect operation without changing which blocks are valid. A change to witness interpretation, monetary arithmetic or required proof of work can split validating nodes and needs explicit compatibility analysis. Do not infer that a change is a soft fork merely because its new rule appears more restrictive; specify old and new acceptance sets and the activation assumptions.

Implement proposals in reviewable branches with tests that distinguish old and new behavior. A failing negative control should demonstrate the intended regression where practical. Update the protocol specification and LaTeX/PDF whitepaper together with the code. Record the exact tested commit, dependencies and compiler configurations. Independent reviews must identify their authors, scope and findings; internal review must not be presented as an external audit.

Storage migrations need their own durability and recovery specification even when consensus bytes do not change. Network changes need cross-version rejection or negotiated compatibility. Wallet changes must account for backups, recovery, network separation and funds already controlled by older keys or policies.

## Activation and emergency response

An activation design must state how independent operators learn the rule, what old nodes do, what data commits the choice, and what happens under partitions or uneven adoption. No developer service, administrative key or undocumented checkpoint may be required for ordinary validation. Deployment of a seed or website does not establish consensus authority.

For a vulnerability, use the [security policy](../SECURITY.md), preserve a reproducer with disposable data, identify affected revisions, and publish the correction and its limitations when disclosure is appropriate. Do not silently redefine already accepted balances, confiscate funds or assume that every operator has installed an emergency release.

Before any launch, the owner must approve permanent monetary policy, initial distribution and genesis after the required core, whitepaper, security and operational work. The owner's first mining and later designated transfer remain separate launch steps. This process does not supply those approvals.
