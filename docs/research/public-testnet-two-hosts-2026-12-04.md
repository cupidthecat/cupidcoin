# Public testnet across two providers

On December 4, 2026, a second `testnet-v1` peer joined the existing
public seed from an Ubuntu 24.04 x86-64 instance on AWS in Ohio. One operator
administered both hosts. The test checks public reachability and independent
block validation on each host. Independent administration, sustained uptime
and recovery from a sustained public network partition remain open in
[issue #7](https://github.com/cupidthecat/cupidcoin/issues/7).

## Packages and configuration

The existing seed used Linux preview 2, revision
`901127c416ee22abb315bbe182f0ba4dbe08dff9`. The AWS peer ran the
attested x86-64 package at `b6e1806041a449a05b9a522025456fb00affb897`.
The downloaded archive had SHA-256
`5405bcf0a7b910a54f1c9b7d21a99519b8a99803a390d3dc68cfc99e18a70e92`.
The running AWS process matched the packaged executable's SHA-256
`7b9a291a763f38509e4a8d489e526eb8e100c468fc5a6a81a45335271dab2976`.
[Core checks](https://github.com/cupidthecat/cupidcoin/actions/runs/47358365776)
[Native packages and attestation](https://github.com/cupidthecat/cupidcoin/actions/runs/47358423330)

The second peer uses a `t3.micro` in Standard mode with an encrypted
8 GiB gp3 root volume. Its dedicated subnet has public IPv4 and IPv6
routes through an internet gateway. TCP 39454 is available over both
address families. SSH is limited to the existing seed's IPv4 address.
The packaged systemd unit runs as `cupidcoin-testnet` with a 512 MiB
memory ceiling and a local Unix RPC socket. It listens on both address
families and bootstraps over the existing seed's IPv4 address.
[Linux deployment guide](../deployment/testnet-v1-linux.md)
[AWS dual-stack routing](https://docs.aws.amazon.com/vpc/latest/userguide/vpc-migrate-ipv6-add.html)

| Peer | Observed IPv4 endpoint | Observed IPv6 endpoint |
| --- | --- | --- |
| Existing seed | `45.56.117.237:39454` | `[2600:3c02::f03c:93ff:fe00:1fbf]:39454` |
| Ohio peer | `3.144.252.148:39454` | `[2600:1f16:e50:3400:8c8d:62ea:50a3:8233]:39454` |

The Ohio addresses identify the instance during this test. The public IPv4
address can change after an EC2 stop and start.

## Sync and restart results

Each observer started with a fresh data directory for each endpoint. A
separate process on AWS probed the seed over both public address families
while the new peer was serving. An observer on the seed host probed the
AWS peer over both families. All four probes completed in one pass,
accepted and verified 14 blocks, and used 12,526 bytes of protocol budget
per pass. All agreed on accumulated work `0x329dd` and the selected tip.

```text
00022698ad5379c692e265189b438731abefd73c380916be2b8be305a4b46aead1e9599c222f9808c6d5671ff396060e
```

The AWS service then restarted with its configured upstream disabled. Its
local RPC reported the retained height-14 tip. Fresh IPv4 and IPv6 clients
again fetched and verified all 14 blocks from the AWS service. The normal
seed connection was restored afterward. The original seed stayed online
throughout. This run exercises serving retained history after restart. A
[separate fork recovery exercise](testnet-wan-fork-recovery-2026-12-04.md)
uses disposable nodes on the same two hosts.

- [AWS to the seed](data/public-testnet-two-hosts-2026-12-04/aws-to-seed.json)
- [Seed host to AWS](data/public-testnet-two-hosts-2026-12-04/seed-to-aws.json)
- [Seed host to AWS after restart without an upstream](data/public-testnet-two-hosts-2026-12-04/aws-without-bootstrap.json)

## Probe from another host

Use a trusted Linux node binary and a host with an external IPv6 route.
Confirm the peer addresses with their operators before running the probe.
Set the height floor using already verified history.

```sh
python3 contrib/check-testnet-peers.py /path/to/cupidcoin \
  45.56.117.237:39454 '[2600:3c02::f03c:93ff:fe00:1fbf]:39454' \
  --min-height 14 --compare-ancestry
```

The [live probe at floor 14](data/public-testnet-two-hosts-2026-12-04/aws-floor-14.json)
passed. The [floor 15 run](data/public-testnet-two-hosts-2026-12-04/aws-floor-15.json)
exited 2, kept the height and tip from each verified view, and reported that
their ancestry still agreed. The [probe guide](../deployment/testnet-v1-linux.md#compare-public-peer-views)
explains the exit codes.
