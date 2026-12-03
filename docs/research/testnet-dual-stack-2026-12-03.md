# Public testnet seed: IPv6 listener qualification

On December 3, 2026, the existing testnet-v1 seed at
`45.56.117.237:39454` gained a second TCP listener at
`[2600:3c02::f03c:93ff:fe00:1fbf]:39454`. The service still runs as
`cupidcoin-testnet`, using the existing executable and chainstate. A UFW
rule permits TCP port 39454 only at the additional IPv6 destination.
The existing IPv4 listener and firewall rule were retained.

The systemd override initially advertised both addresses. A fresh WSL 2
observer replayed the public IPv4 chain and verified height 14 in four
bounded passes. On the server, an unprivileged node with a separate
temporary data directory synchronized all 14 blocks over the IPv6 listener
and then ran `verify`. Both observations returned the same selected tip:

```text
00022698ad5379c692e265189b438731abefd73c380916be2b8be305a4b46aead1e9599c222f9808c6d5671ff396060e
```

Both reported accumulated work `0x329dd`. The local IPv6 synchronization
charged 12,526 protocol bytes. The temporary node did not mine or use a
wallet. The tip matches the [public payment exercise](public-testnet-wallet-2026-12-03.md).

An external TCP connection to the IPv6 address timed out from the Windows
observer, and the new ingress rule recorded no packets. A connection from
the same observer to an unrelated public IPv6 service also timed out.
WSL 2 had no global IPv6 address. These observations establish neither
successful public IPv6 ingress nor a server-side routing failure.

The service was restarted at 18:54:26 UTC with both listeners but only the
verified IPv4 endpoint advertised through discovery. The process was active
with zero automatic restarts; both sockets were present. Prior service
overrides were retained as root-owned backups. Public IPv6 discovery should
remain disabled until a separately operated IPv6 host can connect,
synchronize and verify the chain. A local connection to a global address
does not establish external reachability.

Operators can add an IPv6 listener using `--listen '[IPV6_ADDRESS]:39454'`
alongside their existing IPv4 listener. Permit the exact destination and
port in the host and provider firewalls, retain the existing data directory,
and check both sockets after restarting. From an external IPv6-capable host,
synchronize into a fresh directory and run `verify` before adding an IPv6
`--advertise` endpoint. See the [Linux deployment guide](../deployment/testnet-v1-linux.md).

This exercise changed only the already established valueless testnet service.
It did not generate a genesis block, create a new chain, mine funds or submit
a payment. Independent operator and sustained WAN validation remain open
under [issue #7](https://github.com/cupidthecat/cupidcoin/issues/7).
