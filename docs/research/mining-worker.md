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
size and signature limits. Operations 11 and 12 have requests and replies of
at most 110 and 135 bytes before their length prefixes. Each node has one reward
destination and a shared nonce space. Run only one uncoordinated `mine-worker`
per node to avoid duplicate searches. The coordinated interface below is for
multiple external workers.

## Coordinated mining ranges

The version-one local RPC adds two mining operations. As with operations 11
and 12, the request begins with the network u32 and genesis ID. Successful
responses to the new operations echo those 52 bytes after the status byte.
All integers are unsigned little endian and all hashes are 48 bytes. There is
no second socket or change to peer authentication.

| Operation | Request after scope | Successful response after echoed scope |
| --- | --- | --- |
| 21, allocate range | Empty | 48-byte epoch, first nonce u64, count u64, 132-byte nonce-zero header |
| 22, submit allocated proof | Job ID, epoch, first nonce u64, solved nonce u64 | One byte `0` for stale, or `1` and the accepted block ID |

The count is always 2^20. The first nonce is aligned to that count. The node
stores a range cursor and a lower bound for the current job, so allocation
state occupies constant memory regardless of the number of requests. It never
reassigns a range in a single runtime, and exhaustion rejects a new request
without wrapping the 64-bit nonce space. The first allocation for a new job
generates a nonzero 48-byte epoch with the cryptographic random generator.
The epoch changes when the job is replaced or invalidated. A refresh that
returns the identical job keeps its epoch and existing allocations. Restart
discards the cursor and epoch.

Operation 22 rejects a current-job submission with an unaligned, unissued or
out-of-range nonce or invalid proof. A stale job, epoch or parent returns `0`.
The same template refresh policy as operation 11 applies: the 30-second refresh
is checked when requesting work, not a separate deadline on proof submission.
Successful block acceptance and wallet RPC admission invalidate the retained
job. The server still validates and commits the full block through ordinary
consensus. The client checks the echoed scope and accepted block identity.

The new request frames are at most 166 bytes and new reply frames at most 251
bytes, excluding the four-byte length prefixes. The existing five-second I/O
deadline and 64 KiB service quantum apply. Operation 16 alone retains the
larger full-template reply allowance. The epoch is not a secret or an access
control token: same-UID callers can submit any issued range. This interface
does not isolate workers within the account, collect partial-target shares or
implement Stratum. Older nodes do not support the additional operations and
may reject or disconnect; callers must explicitly select the legacy path if
appropriate. See the
[CLI and file exchange](external-mining-work.md#coordinated-nonce-ranges).

## Relation to mining protocols

Bitcoin's `getblocktemplate` allows a miner to assemble from transaction
data and defines work identifiers for submission. The local service discloses
the fixed header or full template and keeps coinbase and transaction selection
on the owner. Pool extensions add separate share targets, time limits and mutation
rules. [BIP 22](https://bips.dev/22/) · [BIP 23](https://bips.dev/23/)

Stratum V2 separates mining and share submission, job declaration and
template distribution. Pool work for CupidCoin would need a protocol for its
132-byte header, SHA3-384 target and payout rules, along with authenticated
remote transport. The current service distributes full-target work under one
local UID and reward owner.
[Stratum V2 protocol overview](https://stratumprotocol.org/specification/03-protocol-overview/)

## Validation

The testnet-v1 CLI test relays a disposable payment, mines it through the
worker and synchronizes a follower while the mining node is running. The
node rejects an invalid nonce, altered job ID and wrong genesis. When a
competing branch wins, valid proofs for both the old job and its allocated
range are stale. The worker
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
