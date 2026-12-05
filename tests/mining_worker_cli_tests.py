"""Exercise testnet mining, live peers and wallet RPC while the node stays online."""

from contextlib import contextmanager
import hashlib
import json
from pathlib import Path
import select
import socket
import struct
import subprocess
import sys
import tempfile
import time


binary = str(Path(sys.argv[1]).resolve(strict=True))
network = 0x43555054
password = "disposable testnet mining password\n"
checks = 0


def check(condition, message):
    global checks
    if not condition:
        raise AssertionError(message)
    checks += 1


def command(directory, *args, password_input=None, profile="testnet-v1"):
    options = [] if password_input is None else ["--passphrase-fd", "0"]
    return [binary, "--network", profile, "--datadir", str(directory), *options, *map(str, args)]


def run(directory, *args, password_input=None, profile="testnet-v1", success=True):
    result = subprocess.run(command(directory, *args, password_input=password_input, profile=profile),
                            input=password_input, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                            text=True, timeout=45)
    check((result.returncode == 0) == success,
          f"{args[0]} exit {result.returncode}: {result.stderr.strip()}")
    return result.stdout.strip()


def data(directory, *args, **kwargs):
    return json.loads(run(directory, *args, **kwargs))


def endpoints():
    with socket.socket() as one, socket.socket() as two:
        one.bind(("127.0.0.1", 0))
        two.bind(("127.0.0.1", 0))
        return (f"127.0.0.1:{one.getsockname()[1]}", f"127.0.0.1:{two.getsockname()[1]}")


@contextmanager
def service(directory, *options, profile="testnet-v1"):
    process = subprocess.Popen(command(directory, "run", *options, profile=profile),
                               stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    try:
        ready, _, _ = select.select([process.stdout], [], [], 10)
        check(ready and process.stdout.readline().startswith(f"Running {profile} peer service"),
              "node did not start its listeners")
        yield
    finally:
        process.terminate()
        try:
            _, error = process.communicate(timeout=10)
        except subprocess.TimeoutExpired:
            process.kill()
            process.communicate(timeout=5)
            raise AssertionError("mining node did not stop")
        check(process.returncode == 0, f"mining node exit {process.returncode}: {error}")
        check(not (directory / "local-rpc.sock").exists(), "node left the mining socket")


def request(directory, operation, body=b"", version=1):
    with socket.socket(socket.AF_UNIX) as peer:
        peer.settimeout(5)
        peer.connect(str(directory / "local-rpc.sock"))
        payload = bytes((version, operation)) + body
        peer.sendall(struct.pack("<I", len(payload)) + payload)
        peer.shutdown(socket.SHUT_WR)
        reply = bytearray()
        while received := peer.recv(1024):
            reply.extend(received)
    check(len(reply) >= 7 and struct.unpack_from("<I", reply)[0] == len(reply) - 4 and
          reply[4:6] == bytes((version, operation)), "malformed local RPC response")
    return bytes(reply[6:])


def work(directory, scope):
    reply = request(directory, 11, scope)
    check(len(reply) == 133 and reply[0] == 0 and reply[-8:] == bytes(8), "invalid mining job")
    return reply[1:]


def get_nonce(header, valid, first=0, count=5_000_000):
    tag = b"CupidCoin/block/v1"
    prefix = struct.pack("<I", len(tag)) + tag + header[:-8]
    bits = struct.unpack_from("<I", header, 112)[0]
    target = (bits & 0x7fffff) << (8 * ((bits >> 24) - 3))
    for nonce in range(first, first + count):
        proof = hashlib.sha3_384(prefix + struct.pack("<Q", nonce)).digest()
        if (int.from_bytes(proof, "big") <= target) == valid:
            return nonce
    raise AssertionError("test mining proof search exceeded its bound")


def job_id(header):
    tag = b"CupidCoin/block/v1"
    return hashlib.sha3_384(struct.pack("<I", len(tag)) + tag + header).digest()


def submit(directory, scope, job, nonce):
    return request(directory, 12, scope + job_id(job) + struct.pack("<Q", nonce))


def allocation(directory, scope):
    reply = request(directory, 21, scope)
    check(len(reply) == 249 and reply[:53] == b"\x00" + scope and reply[53:101] != bytes(48),
          "invalid coordinated mining allocation")
    first, count = struct.unpack_from("<QQ", reply, 101)
    header = reply[117:]
    check(count == 1 << 20 and first % count == 0 and header[-8:] == bytes(8),
          "invalid coordinated nonce interval")
    return header, reply[53:101], first, count


def submit_allocated(directory, scope, assigned, nonce):
    header, epoch, first, _ = assigned
    return request(directory, 22, scope + job_id(header) + epoch + struct.pack("<QQ", first, nonce))


def wait_parent(directory, scope, expected):
    deadline = time.monotonic() + 15
    while time.monotonic() < deadline:
        job = work(directory, scope)
        if job[8:56].hex() == expected:
            return job
        time.sleep(0.04)
    raise AssertionError("mining job did not follow the new selected tip")


with tempfile.TemporaryDirectory(prefix="cupid-mining-") as temporary:
    root = Path(temporary)
    node, rival, follower = (root / name for name in ("node", "rival", "follower"))
    node.mkdir(mode=0o700)
    genesis = bytes.fromhex(data(node, "info")["tip"])
    scope = struct.pack("<I", network) + genesis
    vault, payment = root / "wallet.vault", root / "payment.tx"
    run(node, "hd-init", vault, password_input=password * 2)
    reward = data(node, "hd-address", vault, "receive", password_input=password)["address"]
    recipient = run(node, "owner-address", "a5" * 48)
    rival_reward = run(node, "owner-address", "b6" * 48)
    funded = data(node, "mine", 13, reward)
    txid = data(node, "hd-create-payment", vault, recipient, 1, "0.001", payment,
                password_input=password)["txid"]
    node_endpoint, rival_endpoint = endpoints()
    with service(node, "--listen", node_endpoint, "--connect", rival_endpoint, "--mine-to", reward,
                 "--refresh-ms", 100, "--retry-initial-ms", 50, "--retry-max-ms", 150):
        check(data(rival, "sync", node_endpoint)["height"] == funded["height"],
              "peer did not synchronize while the mining socket was active")
        competing = data(rival, "mine", 3, rival_reward)
        check(run(follower, "relay", node_endpoint, payment, txid) == txid, "payment relay failed")
        job = work(node, scope)
        check(job == work(node, scope), "stable job changed between requests")
        template = root / "with-payment.template"
        disclosure = data(node, "mining-work", "fetch-template", template)
        check(disclosure["header"] == job.hex() and disclosure["reward_address"] == reward and
              disclosure["reward_atoms"] == 5_000_100_000 and len(disclosure["transactions"]) == 2 and
              disclosure["transactions"][1]["txid"] == txid,
              "full template omitted the relayed payment or its fee")
        raw = template.read_bytes()
        count, reward_size = struct.unpack_from("<II", raw, 188)
        payment_offset = 196 + reward_size
        payment_size = struct.unpack_from("<I", raw, payment_offset)[0]
        check(count == 2 and payment_size == len(raw) - payment_offset - 4 and
              raw[payment_offset + 4:] == payment.read_bytes(), "template changed signed payment bytes")
        check(request(node, 16, scope[:-1] + bytes((scope[-1] ^ 1,))) == b"\x01",
              "template operation accepted the wrong genesis")
        check(request(node, 11, scope[:-1] + bytes((scope[-1] ^ 1,))) == b"\x01" and
              request(node, 1) == b"\x01", "mining socket admitted the wrong genesis or wallet RPC")
        run(node, "mine-worker", 1, profile="private-test", success=False)
        check(submit(node, scope, job, get_nonce(job, False)) == b"\x01",
              "invalid proof was not rejected")
        changed = job[:56] + bytes((job[56] ^ 1,)) + job[57:]
        check(submit(node, scope, changed, 0) == b"\x00\x00" and work(node, scope) == job,
              "altered job changed the mining state")
        solved = data(node, "mine-worker", 1)
        check(solved["height"] == 14 and solved["batches"] > 0, "worker did not accept its solved block")
        check(data(follower, "sync", node_endpoint)["height"] == 14 and
              data(follower, "balance", recipient)["confirmed"] == "1.00000000",
              "peer did not see the payment confirmed by the running node")

        stale = work(node, scope)
        stale_nonce = get_nonce(stale, True)
        assigned = allocation(node, scope)
        check(assigned[0] == stale, "allocated job differed from the retained tip")
        assigned_nonce = get_nonce(assigned[0], True, assigned[2], assigned[3])
        with service(rival, "--listen", rival_endpoint):
            replacement = wait_parent(node, scope, competing["tip"])
            check(submit(node, scope, stale, stale_nonce) == b"\x00\x00" and
                  work(node, scope) == replacement, "valid proof on the old tip affected the new job")
            new_assignment = allocation(node, scope)
            check(new_assignment[0] == replacement and new_assignment[1] != assigned[1] and
                  new_assignment[2] == assigned[2] + assigned[3] and
                  submit_allocated(node, scope, assigned, assigned_nonce) == b"\x00" + scope + b"\x00",
                  "allocated proof on the disconnected branch was not retired")
            solved_again = data(node, "mine-worker", 1)
            check(solved_again["height"] == 17, "worker did not mine on the new selected branch")
        check(data(follower, "sync", node_endpoint)["height"] == 17 and
              data(follower, "balance", recipient)["confirmed"] == "1.00000000",
              "disconnected payment was not confirmed again")
    check(data(node, "verify")["tip"] == solved_again["block"], "reopening did not verify the mined tip")
    with service(node, "--mine-to", reward):
        restarted = data(node, "mine-worker", 1)
        check(restarted["height"] == 18, "restarted mining node did not continue from the persisted tip")
        worker = subprocess.Popen(command(node, "mine-worker", 0), stdout=subprocess.PIPE,
                                  stderr=subprocess.PIPE, bufsize=0)
        try:
            ready, _, _ = select.select([worker.stdout], [], [], 10)
            check(ready, "continuous worker did not report an accepted block")
            first = json.loads(worker.stdout.readline())
            check(first["height"] == 19, "continuous worker did not extend the previous result")
        finally:
            worker.terminate()
            try:
                remaining, error = worker.communicate(timeout=8)
            except subprocess.TimeoutExpired:
                worker.kill()
                worker.communicate(timeout=5)
                raise AssertionError("continuous worker did not stop after a batch")
            check(worker.returncode == 0, f"worker shutdown failed: {error}")
        last = [first, *(json.loads(line) for line in remaining.splitlines())][-1]
    check(data(node, "verify")["tip"] == last["block"], "worker or node shutdown lost accepted work")

    miner, seed, reader = (root / name for name in ("outbound-miner", "seed", "reader"))
    miner.mkdir(mode=0o700)
    seed_endpoint, _ = endpoints()
    with service(seed, "--listen", seed_endpoint):
        with service(miner, "--connect", seed_endpoint, "--announce-blocks", "--mine-to", reward,
                     "--refresh-ms", 1000, "--retry-initial-ms", 50):
            reports = [json.loads(line) for line in run(miner, "mine-worker", 3).splitlines()]
            check([report["height"] for report in reports] == [1, 2, 3], "worker skipped a block")
            mined = reports[-1]
            deadline = time.monotonic() + 10
            while data(reader, "sync", seed_endpoint)["height"] < 3:
                check(time.monotonic() < deadline, "outbound-only miner did not relay its accepted blocks")
                time.sleep(0.05)
            check(data(reader, "verify")["tip"] == mined["block"], "reader verified the wrong offered tip")
    for directory in (miner, seed):
        reopened = data(directory, "verify")
        check(reopened["height"] == 3 and reopened["tip"] == mined["block"],
              "node did not retain the outbound-only miner's chain after restart")

    publisher, seed, reader = (root / name for name in ("fork-publisher", "fork-seed", "fork-reader"))
    longer = data(publisher, "mine", 3, reward)
    shorter = data(seed, "mine", 2, rival_reward)
    seed_endpoint, _ = endpoints()
    with service(seed, "--listen", seed_endpoint):
        check(data(reader, "sync", seed_endpoint)["height"] == 2 and
              data(reader, "verify")["tip"] == shorter["tip"], "reader did not begin on the seed's branch")
        with service(publisher, "--connect", seed_endpoint, "--announce-blocks", "--refresh-ms", 100):
            deadline = time.monotonic() + 10
            received = 0
            while True:
                result = data(reader, "sync", seed_endpoint)
                received += result["new_blocks"]
                if result["height"] == 3:
                    break
                check(time.monotonic() < deadline, "repeated sync stalled the acknowledged fork offers")
                time.sleep(0.1)
            check(received == 3, "reader did not obtain all three competing blocks")
    for directory in (publisher, seed, reader):
        check(data(directory, "verify")["tip"] == longer["tip"], "reopening lost the selected competing branch")

    online, offline = root / "online", root / "offline"
    wallet, payment_request, signed = (root / name for name in ("offline.vault", "review.pay", "signed.tx"))
    run(offline, "hd-init", wallet, password_input=password * 2)
    owner = data(offline, "hd-address", wallet, "receive", password_input=password)["address"]
    change = data(offline, "hd-address", wallet, "change", password_input=password)["address"]
    online.mkdir(mode=0o700)
    funded = data(online, "mine", 13, owner)
    with service(online, "--local-rpc", "--mine-to", reward):
        info = data(online, "rpc-info")
        check(info["tip"] == funded["tip"] and info["tip_height"] == funded["height"],
              "scoped wallet query reported the wrong selected chain")
        initial_estimate = data(online, "rpc-fee-estimate", 1, info["tip"])
        check(initial_estimate["status"] == "insufficient_samples" and
              initial_estimate["observations"] == 0 and initial_estimate["rate_per_kb"] is None,
              "testnet estimator invented evidence from reward-only blocks")
        check(request(online, 1, scope, version=2).startswith(b"\x00" + scope),
              "testnet reply did not echo its scope")
        check(request(online, 1, scope[:-1] + bytes((scope[-1] ^ 1,)), version=2) == b"\x01",
              "testnet wallet accepted a different genesis")
        for other in ("regtest", "private-test"):
            run(online, "rpc-info", profile=other, success=False)
        run(online, "rpc-prepare-payment", owner, recipient, 1, "0.001", payment_request, success=False)
        check(not payment_request.exists(), "testnet permitted single-owner preparation")
        stale = work(online, scope)
        stale_nonce = get_nonce(stale, True)
        assigned = allocation(online, scope)
        check(assigned[0] == stale, "wallet fixture received a different mining job")
        assigned_nonce = get_nonce(assigned[0], True, assigned[2], assigned[3])
        compact_request = root / "compact.pay"
        compact_txid = run(online, "rpc-hd-prepare-payment", change, recipient, "1.25", "0.001",
                           compact_request, owner, change)
        txid = run(online, "rpc-hd-prepare-batches", info["tip"], change, recipient, "1.25", "0.001",
                   payment_request, owner, change)
        review = data(offline, "inspect-payment", payment_request)
        check(compact_txid == txid and compact_request.read_bytes() == payment_request.read_bytes() and
              review["txid"] == txid and review["request_version"] == 3 and review["network"] == "testnet-v1",
              "offline review identified a different payment")
        rate_request = root / "scoped-rate.pay"
        rate_review = data(online, "rpc-hd-prepare-batches-rate", info["tip"], change, recipient,
                           "1.25", 1000, rate_request, owner, change)
        check(rate_review == data(offline, "inspect-payment", rate_request, 1000) and
              rate_review["network"] == "testnet-v1" and rate_review["fee"] == "0.00005486" and
              data(online, "rpc-info")["pending_count"] == 0,
              "Scoped rate preparation disagreed with independent offline review")
        policy_request = root / "scoped-policy.pay"
        policy = (1000, 2000, "0.001", "0", 2, "spend")
        economical = data(online, "rpc-hd-prepare-batches-policy", info["tip"], change, recipient,
                          "1.25", *policy, policy_request, owner, change)
        check(economical == data(offline, "inspect-payment-policy", policy_request, *policy) and
              economical["network"] == "testnet-v1" and economical["fee"] == "0.00005486" and
              economical["excess_fee"] == "0.00000000" and data(online, "rpc-info")["pending_count"] == 0,
              "Scoped economical request preserves network, exact fee and no reservations")
        run(offline, "hd-sign-payment", wallet, 0, payment_request, txid, recipient, "1.25", "0.001",
            signed, password_input=password)
        check(not offline.exists(), "offline signer created chainstate")
        check(run(online, "rpc-submit", signed, txid) == txid and
              data(online, "rpc-info")["pending_count"] == 1, "online payment was not queued")
        check(len(data(online, "rpc-watch-pending", recipient)["entries"]) == 1,
              "running node did not report the pending payment")
        check(submit(online, scope, stale, stale_nonce) == b"\x00\x00" and
              work(online, scope)[56:104] != stale[56:104],
              "payment admission did not replace the cached mining template")
        new_assignment = allocation(online, scope)
        check(new_assignment[1] != assigned[1] and new_assignment[2] == assigned[2] + assigned[3] and
              submit_allocated(online, scope, assigned, assigned_nonce) == b"\x00" + scope + b"\x00",
              "payment admission left the old allocated job usable")
        confirmed = data(online, "mine-worker", 1)
        fees = data(online, "rpc-fee-observe", 1)
        estimate = data(online, "rpc-fee-estimate", 1)
        check(estimate["observations"] == 1 and estimate["successes"] == 1 and
              estimate["status"] == "insufficient_samples" and estimate["rate_per_kb"] is None,
              "scoped estimator did not observe the actual admitted and confirmed payment")
        watch = data(online, "rpc-watch-balance", recipient)
        check(confirmed["height"] == 14 and data(online, "rpc-info")["pending_count"] == 0 and
              fees["transactions"] == 1 and fees["total_fee_units"] == 100000 and
              watch["confirmed"] == "1.25000000",
              "new template did not confirm the accepted payment and fee")
    check(data(online, "watch-balance", recipient) == watch and
          data(online, "verify")["tip"] == confirmed["block"], "reopening lost the confirmed payment")
    check(data(online, "fee-estimate", 1) == estimate,
          "named testnet estimator evidence was lost on reopening")

    next_change = data(offline, "hd-address", wallet, "change", password_input=password)["address"]
    original_request, bumped_request, original_signed, bumped_signed = (
        root / name for name in ("replace-original.pay", "replace-bumped.pay", "replace-original.tx", "replace-bumped.tx"))
    with service(online, "--local-rpc", "--mine-to", reward):
        tip = data(online, "rpc-info")["tip"]
        original_id = run(online, "rpc-hd-prepare-batches", tip, next_change, recipient, "1", "0.001",
                          original_request, owner, change, next_change)
        original = data(offline, "inspect-payment", original_request)
        run(offline, "hd-sign-payment", wallet, 1, original_request, original_id, recipient, "1", "0.001",
            original_signed, password_input=password)
        original_request.unlink()
        check(run(online, "rpc-submit", original_signed, original_id) == original_id,
              "original payment was not admitted before mining allocation")
        original_work = allocation(online, scope)
        bump_command = "rpc-prepare-pending-fee-bump"
        run(online, bump_command, original_id, next_change, recipient, "1", "0.002", bumped_request,
            profile="private-test", success=False)
        for old_id, change_owner, receiver, amount in (
            (original_id, change, recipient, "1"),
            (original_id, next_change, owner, "1"),
            (original_id, next_change, recipient, "2"),
            ("42" * 48, next_change, recipient, "1"),
        ):
            run(online, bump_command, old_id, change_owner, receiver, amount, "0.002", bumped_request, success=False)
            check(not bumped_request.exists(), "Rejected pending fee preparation published a request")
        bump = data(online, bump_command, original_id, next_change, recipient, "1", "0.002", bumped_request)
        bumped_id = bump["txid"]
        check(not original_request.exists() and bump["original_txid"] == original_id and
              bump["original_fee"] == "0.00100000" and bump["fee"] == "0.00200000" and
              bump["inputs"] == original["inputs"] and bump["recipient"] == recipient and
              bump["amount"] == "1.00000000" and bump["change_owner"] == next_change and
              data(online, "rpc-transaction-status", original_id)["status"] == "pending",
              "Fee bump without the original request did not preserve the pending payment's reviewed terms")
        run(offline, "hd-sign-payment", wallet, 0, bumped_request, bumped_id, recipient, "1", "0.002",
            bumped_signed, password_input=password, success=False)
        check(not bumped_signed.exists(), "Replacement signer accepted a different change branch index")
        run(offline, "hd-sign-payment", wallet, 1, bumped_request, bumped_id, recipient, "1", "0.002",
            bumped_signed, password_input=password)
        check(bumped_signed.stat().st_size + 4 == bump["framed_bytes"], "Signed replacement differs from its quote")
        original_nonce = get_nonce(original_work[0], True, original_work[2], original_work[3])
        invalid_nonce = get_nonce(original_work[0], False, original_work[2], original_work[3])
        run(online, "rpc-replace-pending", bumped_signed, original_id, bumped_id, "0.0019", success=False)
        retained_work = allocation(online, scope)
        check(retained_work[:2] == original_work[:2] and
              retained_work[2] == original_work[2] + original_work[3] and
              submit_allocated(online, scope, original_work, invalid_nonce) == b"\x01",
              "rejected replacement invalidated the live mining epoch or its issued range")
        check(data(online, "rpc-transaction-status", original_id)["status"] == "pending" and
              data(online, "rpc-transaction-status", bumped_id)["status"] == "unknown",
              "rejected replacement altered the pending payment")
        check(run(online, "rpc-replace-pending", bumped_signed, original_id, bumped_id, "0.002") == bumped_id,
              "scoped explicit replacement was not acknowledged")
        bumped_work = allocation(online, scope)
        check(bumped_work[0][8:56] == original_work[0][8:56] and
              bumped_work[0][56:104] != original_work[0][56:104] and
              bumped_work[1] != original_work[1] and bumped_work[2] == retained_work[2] + retained_work[3] and
              submit_allocated(online, scope, original_work, original_nonce) == b"\x00" + scope + b"\x00",
              "successful same-tip replacement did not retire the old mining epoch")
        check(data(online, "rpc-transaction-status", original_id)["status"] == "unknown" and
              data(online, "rpc-transaction-status", bumped_id)["status"] == "pending",
              "successful replacement did not exchange the pending IDs")
        bumped_nonce = get_nonce(bumped_work[0], True, bumped_work[2], bumped_work[3])
        solved_id = job_id(bumped_work[0][:-8] + struct.pack("<Q", bumped_nonce))
        check(submit_allocated(online, scope, bumped_work, bumped_nonce) == b"\x00" + scope + b"\x01" + solved_id,
              "new mining epoch did not accept its allocated replacement proof")
        check(data(online, "rpc-transaction-status", bumped_id)["status"] == "confirmed" and
              data(online, "rpc-transaction-status", original_id)["status"] == "unknown" and
              data(online, "rpc-fee-observe", 1)["total_fee_units"] == 200000,
              "new mining job did not confirm the exact replacement and approved fee")
        next_request = root / "confirmed-bump.pay"
        run(online, bump_command, bumped_id, next_change, recipient, "1", "0.003", next_request, success=False)
        check(not next_request.exists(), "A confirmed payment was available as a pending replacement")
    check(data(online, "verify")["tip"] == solved_id.hex() and
          data(online, "transaction-status", bumped_id)["status"] == "confirmed" and
          data(online, "watch-balance", recipient)["confirmed"] == "2.25000000",
          "Reopening changed the replacement confirmation or the recipient's balance")

    private = root / "private"
    private.mkdir(mode=0o700)
    private_genesis = data(private, "info", profile="private-test")["tip"]
    private_endpoint, _ = endpoints()
    with service(private, "--local-rpc", "--listen", private_endpoint, profile="private-test"):
        check(data(private, "rpc-info", profile="private-test")["tip"] == private_genesis,
              "private-test RPC reported the wrong genesis")
        check(data(private, "rpc-fee-estimate", 1, private_genesis, profile="private-test")["rate_per_kb"] is None,
              "empty private-test estimator supplied a rate")
        run(private, "rpc-fee-estimate", 1, profile="testnet-v1", success=False)
        run(private, "rpc-info", success=False)
        private_scope = struct.pack("<I", 0x43555049) + bytes.fromhex(private_genesis)
        check(request(private, 21, private_scope) == b"\x01",
              "wallet-only service exposed mining allocation")

print(f"{checks} mining worker, peer and wallet RPC checks passed")
