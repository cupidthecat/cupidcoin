# Optional DNS bootstrap on testnet-v1

Operators can resolve a seed of their choice before starting or while separately
operating a node. For example, with a placeholder hostname and port:

```sh
cupidcoin --network testnet-v1 resolve-seed seed.example:12345
```

The command prints up to 16 distinct public numeric TCP endpoints, one per line.
It keeps the first eligible address from each IPv4 /24 or IPv6 /48 prefix and
alternates IPv4 and IPv6 while both families have candidates, beginning with the
first eligible family in the resolver's list. Remaining slots can be filled by
either family. This prevents repeated addresses in one prefix or an early list
of one family from crowding out other eligible prefixes and families within the
scan limit.
Review the results and supply the desired addresses to the existing
`cupidcoin --network testnet-v1 run --connect ENDPOINT` command. IPv4 and
IPv6 answers use the same normalization and public address policy as solicited
peer discovery. The seed must be a fully qualified ASCII hostname with a numeric
port in 1024..65535. No address is dialed by the resolver, and no node data
directory is opened. Regtest and private-test reject this command.

There are no built-in seeds, automatic DNS lookups or DNS retries. The regular
peer commands still require numeric endpoints and may run independently of any
DNS service. Resolution uses the operating system's name service, which may
consult local configuration as well as DNS. The application examines at most
256 returned records and retains at most 16 candidates of each address family
before selecting the final 16. This bounds application processing and output but does
not bound the memory or latency inside the system resolver. The command runs
separately so a slow lookup cannot delay the node owner loop or its shutdown.

DNS answers are routing hints. They do not authenticate peers, identify the
correct chain or establish that the listed nodes are reachable. Distinct prefixes
or families do not establish independent operators. The seed can omit usable
addresses or control several prefixes. The first candidate in a prefix may also
be unreachable while another address in that prefix works; operators can still
configure any valid numeric endpoint explicitly. Every subsequent
connection must pass the existing network and genesis handshake before
synchronization, followed by the normal chain validation rules. An operator can
use several independently selected sources or continue with numeric peers if
DNS is unavailable. No seed operator, hostname or public deployment is selected
by this change.
