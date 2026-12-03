# Local mining worker

A node started with `run --mine-to ADDRESS` assembles a block from its selected
tip and pending transactions. The node operator chooses the reward address.
The worker connects through `local-rpc.sock` and searches on its own process.
The node keeps its normal peer listeners and synchronization scheduler.
Run a node and worker under the same account in a private node directory.

`mine-worker COUNT` reports each acknowledged block with its height, hash,
nonce and batch count. Use `0` to continue until a stop signal. The worker
inspects stop and refreshes its job between batches of at most 65,536 hashes.
It retains the next nonce while the header is unchanged within that process.
A restarted worker starts at nonce zero for the current job. An I/O or proof
rejection stops the worker. Before restarting after a lost acknowledgment,
check the selected chain for the submitted block.

The [offline work exchange](external-mining-work.md) provides bounded,
explicit nonce ranges and a portable proof file for separately operated
search processes. It uses the same mining RPC and retained job.

## Job and proof

The mining socket uses the authenticated, same-effective-UID Unix RPC
transport. `--mine-to` enables mining operations and `--local-rpc` enables
wallet operations. Pass both flags to serve both on the same socket.
Each flag works on regtest, private-test and testnet-v1.
The usual four-byte length prefix and version-one RPC framing apply.
Both operation bodies begin with the four-byte little-endian network ID and
the 48-byte genesis ID.

| Operation | Remaining request body | Successful reply body |
| --- | --- | --- |
| 11, get mining header | Empty | 132-byte header with nonce zero |
| 12, submit nonce | 48-byte nonce-zero header ID, eight-byte little-endian nonce | One byte `0` for stale, or `1` followed by the accepted block ID |

The runtime retains one template. It replaces it at the next header request
after its parent leaves the selected tip, a wallet RPC submission succeeds,
or 30 seconds elapse. Payments arriving over the peer network can wait for
the next refresh. The proof request changes only the nonce.
If its identifier or parent is stale, the node leaves state untouched. If a
nonce solves the retained header, the node validates and commits the full
retained block through its ordinary admission path. It acknowledges the
resulting block ID after that operation returns.

The owner still assembles and validates blocks synchronously. Nonce search
and socket waits happen outside that work. Templates have the existing block
size and signature limits. Mining requests and replies are at most 110 and 135
bytes before their length prefixes. Each node has one reward destination and
a shared nonce space. Run one CPU worker per node to avoid duplicate searches.

## Relation to mining protocols

Bitcoin's `getblocktemplate` allows a miner to assemble from transaction
data and defines work identifiers for submission. The local service passes
only the fixed header and keeps coinbase and transaction selection on the
owner. Pool extensions add separate share targets, time limits and mutation
rules. [BIP 22](https://bips.dev/22/) · [BIP 23](https://bips.dev/23/)

Stratum V2 separates mining and share submission, job declaration and
template distribution. Pool work for CupidCoin would need a protocol for its
132-byte header, SHA3-384 target and payout rules, along with authenticated
remote transport. The current service is a local solo interface.
[Stratum V2 protocol overview](https://stratumprotocol.org/specification/03-protocol-overview/)

## Validation

The testnet-v1 CLI test relays a disposable payment, mines it through the
worker and synchronizes a follower while the mining node is running. The
node rejects an invalid nonce, altered job ID and wrong genesis. When a
competing branch wins, a valid proof for the old job is stale. The worker
mines a replacement confirmation and continues after the node and worker
restart.

The long-search fixture uses a synthetic regtest ancestry. Its height-two
job has compact target `0x2e00ffff` and
first valid nonce `45,364,299`. A follower repeatedly synchronizes and
verifies while the worker searches. The two nodes then verify the same tip.
The fixture pins its median-time input, so it requires a wall clock before
synthetic Unix time `2000000002` within the fixture's future allowance.

On an Intel Core i7-13700H under WSL 2, the GCC 13.3 Release worker found
the nonce after 693 batches in 46.545 seconds. The follower completed 132
verified synchronization calls while hashing was still in progress. A call
took 0.1000 seconds at the median and at most 0.2739 seconds in this run.
Those timings include launching the follower command and verifying its
retained one-block history. [Run record](../benchmarks/mining-worker-2026-12-03.json)

```sh
cmake -S . -B build -DCUPID_BENCHMARKS=ON -DCMAKE_BUILD_TYPE=Release
cmake --build build --target cupidcoin mining_worker_fixture
python3 contrib/measure-mining-worker.py build/mining_worker_fixture build/cupidcoin
```

## Two-host testnet-v1 run

On December 3, 2026, a separate Linux server and a WSL 2 peer ran the same
static x86-64 build. The server ran the node and worker under an unprivileged
account. Both ends of the SSH forward bound IPv4 loopback. The WSL peer
stopped after two blocks and resumed in a fresh process to height 13. It
relayed a signed disposable payment, and the worker confirmed it at height
14 while the remote node stayed online. After the node restarted, another
worker extended the chain to height 15. Both nodes verified the same tip and
the same `1.00000000` confirmed recipient balance. The scratch directories
and services were removed after the run. [Run record](mining-worker-cross-host-2026-12-03.json)

The build used OpenSSL 3.5.10 and SQLite 3.54.1 with static linking. As in the
earlier [private-test run](private-test-cross-host-2026-12-03.md), the linker
reported warnings for platform-dependent dynamic lookups. The run used
numeric endpoints and the built-in cryptographic provider. Public reachability,
release portability, independent operators and sustained mining require
separate evidence.
