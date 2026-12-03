# Private-test synchronization and reorganization across two hosts

December 3, 2026

A WSL 2 node and a separate Linux server ran the private-test profile using
the same x86-64 executable. Both listeners and both SSH forwards were bound to
IPv4 loopback. The server ran the node and fixture under an unprivileged UID
in a temporary directory. One operator controlled both hosts. The test used
disposable signing keys and existing private-test consensus parameters.

| Step | Observed result |
| --- | --- |
| Bounded initial download | WSL imported three blocks and stopped at the requested limit. A fresh process resumed to the same height-100 tip as the server. |
| Relay and confirmation | WSL sent the signed fixture payment over TCP through the SSH forward. The server acknowledged the transaction identifier, retained the payment after shutdown and confirmed it at height 101. |
| Partition and reorganization | WSL mined two blocks on its height-100 branch. The server then synchronized in the reverse direction, selected the height-102 branch, removed the disconnected receipt and recovered the payment into its pending pool. |
| Reconfirmation | The server mined a replacement confirmation at height 103. WSL imported it, matched the server's tip and reported a confirmed balance of `1.00000000` for the fixture recipient. Both nodes completed `verify`. |

The [run record](private-test-cross-host-2026-12-03.json) includes the exact
source revision and SHA-256 digests of both test binaries. The complete
bounded orchestration took 13.97 seconds, including setup. The run did not
measure throughput or sustained operation.

## Reproduce the test

Use the source revision in the run record and build the project's pinned
OpenSSL 3.5.10 and SQLite 3.54.1 dependencies. The WSL build's dynamic
executable required glibc symbols newer than the server's glibc 2.35. The
test used a static Release build to run identical bytes on both machines.
Linker warnings about dynamic lookup in the static OpenSSL library remain
relevant to deployment. This run exercised numeric loopback endpoints and
the built-in provider.

```sh
cmake -S . -B build-cross-host -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_EXE_LINKER_FLAGS=-static -DOPENSSL_USE_STATIC_LIBS=ON \
  -DOPENSSL_ROOT_DIR="$PWD/.deps/openssl" -DCMAKE_PREFIX_PATH="$PWD/.deps/sqlite"
cmake --build build-cross-host --target cupidcoin private_test_fixture
```

1. Create separate temporary directories on the two hosts. Transfer the two
   binaries and compare their SHA-256 digests. Run `private_test_fixture DIR`
   on the server. It provides the private node's data directory, a signed
   transaction and public payer, recipient and transaction identifiers.
2. Set up loopback-only local and reverse SSH forwards. Start the server with
   `cupidcoin --network private-test --datadir DIR/private run --listen ENDPOINT`.
   Use `--network private-test` and an explicit `--datadir` for every command
   on both hosts. From an empty data directory on the other host, run
   `sync ENDPOINT --max-blocks 3` and then `sync ENDPOINT`. Compare both tips.
   Send the signed `private.tx` with `relay ENDPOINT FILE TXID` and check the
   identifier.
3. Stop the server listener. On the server, `mine 1 PAYER` confirms the payment.
   On the other host, `mine 2 PAYER` produces the competing branch from height
   100. Start that host's listener and synchronize the server through the
   reverse forward. Check the selected tip, `info` and `balance RECIPIENT`.
4. Stop the competing listener, mine one block on the server, and synchronize
   the other host through the forward connection. Run `verify` and compare
   tips and confirmed balances after both services stop.

The working run reused one SSH session for the forwards and remote commands.
Earlier attempts encountered an SSH reset and failed to reopen a Windows-owned
output stream from WSL. Opening the node log inside Linux let the WSL service
start, and the runtime's signal handler let both nodes stop cleanly.

Public reachability, independent operators, long-duration testing, wallet
recovery across hosts and mainnet readiness require separate evidence.
