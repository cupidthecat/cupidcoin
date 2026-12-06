#!/usr/bin/env python3
"""Check a testnet reorganization across two SSH hosts using disposable state."""

import argparse
from collections import deque
from contextlib import ExitStack, contextmanager
from dataclasses import dataclass
from datetime import datetime, timezone
import json
import os
from pathlib import Path
from queue import Empty, Queue
import re
import secrets
import shlex
import socket
import subprocess
import sys
import tempfile
from threading import Thread


PROFILE = "testnet-v1"
VIEW_FIELDS = ("height", "tip", "chainwork")
WORKSPACE_PATTERN = r"/tmp/cupid-wan-reorg\.[A-Za-z0-9]+"
REMOTE_WORKER = """\
import json
import subprocess
import sys

print(json.dumps({"ready": True}), flush=True)
for line in sys.stdin:
    try:
        request = json.loads(line)
        secret = request["stdin"]
        result = subprocess.run(request["command"], input=secret,
                                stdin=subprocess.DEVNULL if secret is None else None,
                                capture_output=True, text=True, encoding="utf-8",
                                errors="replace", timeout=40)
        response = {"status": result.returncode, "output": result.stdout, "error": result.stderr}
    except (OSError, subprocess.TimeoutExpired) as error:
        response = {"status": -1, "output": "", "error": str(error)}
    print(json.dumps(response), flush=True)
"""
CHECK_BLOCK_PAYMENT = """\
from hashlib import sha256
from pathlib import Path
from struct import unpack_from
import sys

block = Path(sys.argv[1]).read_bytes()
signed = Path(sys.argv[2]).read_bytes()
# A 132-byte header precedes the transaction count and length-prefixed transactions.
(count,) = unpack_from("<I", block, 132)
if count != 2:
    raise ValueError("expected a coinbase and a single payment")
offset = 136
for index in range(count):
    (size,) = unpack_from("<I", block, offset)
    offset += 4
    if index == 1 and signed != block[offset:offset + size]:
        raise ValueError("confirmed transaction differs from the exact signed bytes")
    offset += size
if offset != len(block):
    raise ValueError("unexpected block length")
print(sha256(signed).hexdigest())
"""
DECODE_INPUT = """\
import json
from pathlib import Path
from struct import unpack_from
import sys

# Version, network, kind and three 64-bit fields precede the input count.
raw = Path(sys.argv[1]).read_bytes()
version, network, kind = unpack_from("<IIB", raw)
count, txid, index = unpack_from("<I48sI", raw, 33)
if (version, network, kind, count) != (1, 0x43555054, 0, 1):
    raise ValueError("expected one input in a regular testnet-v1 transaction")
print(json.dumps({"txid": txid.hex(), "index": index}))
"""


def require(condition, message):
    if not condition:
        raise RuntimeError(message)


class TestNode:
    def node(self, *args, reference=False, secret=None):
        options = () if reference else self.state_options
        password = () if secret is None else ("--passphrase-fd", "0")
        command = ["timeout", "35s", self.binary, "--network", PROFILE, "--datadir",
                   self.scratch, *options, *password, *map(str, args)]
        return self.execute(self.as_operator(command), secret=secret)

    def report(self, *args, reference=False, secret=None):
        return json.loads(self.node(*args, reference=reference, secret=secret))


@dataclass
class Remote(TestNode):
    ssh: tuple[str, ...]
    host: str
    binary: str
    scratch: str = ""
    run_as: str | None = None
    state_options: tuple[str, ...] = ()
    worker: subprocess.Popen | None = None
    replies: Queue | None = None
    errors: deque | None = None

    def as_operator(self, command):
        if self.run_as is None:
            return command
        return ["runuser", "-u", self.run_as, "--", *command]

    def ssh_command(self, command, forwarding=()):
        return [*self.ssh, *forwarding, "--", self.host, shlex.join(command)]

    def response(self, timeout):
        try:
            line = self.replies.get(timeout=timeout)
        except Empty as error:
            raise RuntimeError(f"{self.host}: timed out waiting for SSH worker") from error
        require(line, f"{self.host}: SSH worker disconnected: {''.join(self.errors).strip()}")
        return json.loads(line)

    def execute(self, command, *, secret=None):
        try:
            self.worker.stdin.write(json.dumps({"command": command, "stdin": secret}) + "\n")
            self.worker.stdin.flush()
        except OSError as error:
            raise RuntimeError(f"{self.host}: SSH worker disconnected") from error
        reply = self.response(45)
        require(reply["status"] == 0,
                f"{self.host}: {command[0]} exited {reply['status']}: {reply['error'].strip()}")
        return reply["output"].strip()

@dataclass
class Local(TestNode):
    binary: str
    scratch: str
    state_options: tuple[str, ...] = ()
    host = "local observer"

    def as_operator(self, command):
        return command

    def execute(self, command, *, secret=None):
        result = subprocess.run(command, input=secret, stdin=subprocess.DEVNULL if secret is None else None,
                                capture_output=True, text=True, timeout=40)
        require(result.returncode == 0, f"{self.host}: {command[0]} exited {result.returncode}: "
                f"{result.stderr.strip()}")
        return result.stdout.strip()


def open_process(node, command, forwarding=()):
    if isinstance(node, Remote):
        command = node.ssh_command(command, forwarding)
    return subprocess.Popen(command,
                            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                            text=True, encoding="utf-8", errors="replace")


@contextmanager
def prepare(ssh, host, binary, digest, run_as=None):
    remote = Remote(ssh, host, binary, run_as=run_as, replies=Queue(), errors=deque(maxlen=20))
    with open_process(remote, ["python3", "-u", "-c", REMOTE_WORKER]) as process:
        remote.worker = process

        def collect_replies():
            for line in process.stdout:
                remote.replies.put(line)
            remote.replies.put(None)

        reply_reader = Thread(target=collect_replies, daemon=True)
        error_reader = Thread(target=remote.errors.extend, args=(process.stderr,), daemon=True)
        reply_reader.start()
        error_reader.start()
        try:
            require(remote.response(12).get("ready"), f"{host}: SSH worker did not start")
            uid = remote.execute(remote.as_operator(["id", "-u"]))
            require(uid.isdecimal() and int(uid) != 0, f"{host}: test nodes require an unprivileged user")
            received = remote.execute(["sha256sum", "--", binary]).split()
            require(received and received[0] == digest, f"{host}: binary digest differs")
            root = remote.execute(remote.as_operator(["mktemp", "-d", "/tmp/cupid-wan-reorg.XXXXXXXX"]))
            require(re.fullmatch(WORKSPACE_PATTERN, root), f"{host}: unexpected scratch path")
            remote.scratch = root
            try:
                yield remote
            finally:
                unwinding = sys.exc_info()[0] is not None
                try:
                    remote.execute(remote.as_operator(["rm", "-rf", "--", root]))
                except RuntimeError as error:
                    print(f"{host}: cleanup failed for {root}: {error}", file=sys.stderr)
                    if not unwinding:
                        raise
        finally:
            process.stdin.close()
            try:
                process.wait(timeout=5)
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait(timeout=5)
            reply_reader.join(timeout=5)
            error_reader.join(timeout=5)


@contextmanager
def prepare_local(binary, digest):
    require(os.geteuid() != 0, "The local observer requires an unprivileged Linux user")
    with tempfile.TemporaryDirectory(prefix="cupid-wan-reorg.") as root:
        node = Local(binary, root)
        received = node.execute(["sha256sum", "--", binary]).split()
        require(received and received[0] == digest, "Local observer binary digest differs")
        yield node


@contextmanager
def forwarding_session(remote, command, forwarding, readiness, stopped=None):
    with open_process(remote, command, forwarding) as process:
        first_line = Queue(maxsize=1)
        reader = Thread(target=lambda: first_line.put(process.stdout.readline()), daemon=True)
        reader.start()
        try:
            try:
                ready = first_line.get(timeout=12)
            except Empty as error:
                raise RuntimeError(f"{remote.host}: SSH session did not report readiness") from error
            require(ready.strip() == readiness, f"{remote.host}: unexpected readiness: {ready.strip()}")
            yield
        finally:
            process.stdin.close()
            process.stdin = None
            try:
                output, errors = process.communicate(timeout=12)
            except subprocess.TimeoutExpired:
                process.kill()
                process.communicate(timeout=5)
                raise RuntimeError(f"{remote.host}: SSH session did not stop")
            require(process.returncode == 0 and (stopped is None or stopped in output),
                    f"{remote.host}: SSH session did not stop cleanly: {errors.strip()}")


@contextmanager
def reverse_forward(observer, forwarded_port, local_port):
    reverse = ("-R", f"127.0.0.1:{forwarded_port}:127.0.0.1:{local_port}")
    ready = "Reverse forward ready"
    with forwarding_session(observer, ["bash", "-c", f"echo '{ready}'; read -r stop || true"], reverse, ready):
        listeners = observer.execute(["ss", "-ltnH", "sport", "=", f":{forwarded_port}"]).splitlines()
        require(len(listeners) == 1 and listeners[0].split()[3] == f"127.0.0.1:{forwarded_port}",
                "Reverse SSH forward did not bind exclusively to IPv4 loopback")
        yield


@contextmanager
def listen(sender, listener_port, forwarding):
    node = shlex.join(["timeout", "--preserve-status", "150s", sender.binary, "--network", PROFILE,
                       "--datadir", sender.scratch, *sender.state_options,
                       "run", "--listen", f"127.0.0.1:{listener_port}"])
    command = sender.as_operator(["bash", "-c", f"""
# Open the node's output pipes as its service user. It reopens those
# descriptors through /proc/self/fd to avoid altering the caller's mode.
{node} > >(cat) 2> >(cat >&2) &
pid=$!
trap 'kill -TERM "$pid" 2>/dev/null || true' EXIT
read -r stop || true
kill -TERM "$pid" 2>/dev/null || true
wait "$pid"
"""])
    with forwarding_session(sender, command, forwarding,
                            f"Running {PROFILE} peer service with 1 listener(s) and 0 configured peer(s)",
                            f"Stopped {PROFILE} peer service"):
        yield


@contextmanager
def connected(observer, sender, forwarded_port, listener_port):
    endpoint = f"127.0.0.1:{forwarded_port}"
    with ExitStack() as connections:
        forwarding = ()
        if isinstance(sender, Local):
            connections.enter_context(reverse_forward(observer, forwarded_port, listener_port))
        else:
            local_port = forwarded_port
            if isinstance(observer, Remote):
                with socket.socket() as reservation:
                    reservation.bind(("127.0.0.1", 0))
                    local_port = reservation.getsockname()[1]
                connections.enter_context(reverse_forward(observer, forwarded_port, local_port))
            forwarding = ("-L", f"127.0.0.1:{local_port}:127.0.0.1:{listener_port}")
        connections.enter_context(listen(sender, listener_port, forwarding))
        yield endpoint


def same_view(left, right):
    return all(left[key] == right[key] for key in VIEW_FIELDS)


def bootstrap(remote, endpoint):
    for _ in range(8):
        sync = remote.report("sync", endpoint, "--max-blocks", 64, "--max-bytes", 16777216,
                             "--max-time-ms", 10000)
        if sync["stop"] == "complete":
            view = remote.report("verify")
            require(view["network"] == PROFILE and view["height"] == sync["height"] and view["height"] > 0,
                    f"{remote.host}: incomplete public testnet history")
            return view
        require(sync["new_blocks"] > 0, f"{remote.host}: bootstrap stalled")
    raise RuntimeError(f"{remote.host}: bootstrap exceeded eight passes")


def mine(remote, parent, count, address):
    mined = remote.report("mine", count, address)
    verified = remote.report("verify")
    require(same_view(mined, verified) and verified["height"] == parent["height"] + count,
            f"{remote.host}: fork did not verify at the expected height")
    anchors = remote.report("chain-anchors", verified["tip"], parent["height"], reference=True)
    require(anchors["anchors"] == [{"height": parent["height"], "hash": parent["tip"]}],
            f"{remote.host}: fork does not descend from the common tip")
    return verified


def prepare_payment(observer, sender, public, ports, miner_address):
    password = secrets.token_hex(24) + "\n"
    alice, bob, backup, restored, signed = (f"{observer.scratch}/{name}" for name in
                                           ("alice.chd", "bob.chd", "backup.chd", "restored.chd", "payment.tx"))
    for wallet in (alice, bob):
        observer.node("hd-init", wallet, reference=True, secret=password * 2)
    observer.node("hd-backup", bob, backup, reference=True, secret=password * 3)
    backup_digest = file_digest(observer, backup)
    recipient = observer.report("hd-address", bob, "receive", reference=True, secret=password)
    require(recipient["index"] == 0, "Fixture recipient must have one issued receive address")
    payee = recipient["address"]
    payout = observer.report("hd-address", alice, "receive", reference=True, secret=password)["address"]
    # One funding block and eleven successors make it spendable in the next block.
    funding = mine(observer, public, 1, payout)
    common = mine(observer, funding, 11, miner_address)
    with connected(sender, observer, *ports) as endpoint:
        require(same_view(common, bootstrap(sender, endpoint)), "Publisher did not verify the private funding chain")
    receipt = observer.report("hd-create-payment", alice, payee, "1.25", "0.001", signed,
                              reference=True, secret=password)
    txid = receipt["txid"]
    require(receipt["input_count"] == 1 and receipt["amount"] == "1.25000000" and
            receipt["fee"] == "0.00100000" and observer.node("submit", signed, txid, reference=True) == txid,
            "Observer did not admit the reviewed payment")
    observer.node("hd-restore", backup, restored, reference=True, secret=password * 3)
    return common, txid, payee, signed, backup, backup_digest, restored, password


def payment_state(node, txid, payee, view, status, *, height=None):
    observation = node.report("transaction-status", txid)
    require(observation == {"txid": txid, "tip": view["tip"], "tip_height": view["height"], "status": status},
            f"{node.host}: expected payment {status} at height {view['height']}")
    expected_pending = [{"txid": txid, "received": "1.25000000", "spent": "0.00000000"}] if status == "pending" else []
    require(node.report("pending-history", payee)["entries"] == expected_pending,
            f"{node.host}: pending recipient activity differs")
    if height is not None:
        entries = node.report("history", payee, height, 1, view["tip"])["entries"]
        require(len(entries) == 1 and entries[0]["txid"] == txid and entries[0]["height"] == height and
                entries[0]["received"] == "1.25000000" and entries[0]["spent"] == "0.00000000" and
                not entries[0]["coinbase"], f"{node.host}: confirmed recipient activity differs")
        return entries[0]["block"]


def block_payment_digest(observer, block, signed, label):
    path = f"{observer.scratch}/{label}.block"
    observer.node("export-block", block, path)
    return observer.execute(observer.as_operator(["python3", "-c", CHECK_BLOCK_PAYMENT, path, signed]))


def file_digest(node, path):
    return node.execute(node.as_operator(["sha256sum", "--", path])).split()[0]


def scan_backup(observer, wallet, password, payee, view, expected):
    digest = file_digest(observer, wallet)
    output = observer.node("hd-recovery-scan", wallet, 1, 0, view["tip"], secret=password)
    *pages, summary = [json.loads(line) for line in output.splitlines()]
    received = [(m["owner"]["address"], m["confirmed"]) for page in pages for m in page["matches"]]
    require(summary["tip"] == view["tip"] and summary["issuance_suspended"] and
            not summary["issuance_complete"] and not summary["counters_advanced"] and
            received == ([(payee, "1.25000000")] if expected else []) and
            digest == file_digest(observer, wallet),
            "Recovery scan did not preserve the suspended backup or report the selected receipt")
    return digest


def spend_recovered(observer, sender, ports, view, txid, payee, restored, password, miner_address):
    page = observer.report("watch-utxos", 2, payee)
    entries = page["entries"]
    require(page["tip"] == view["tip"] and page["cursor"] is None and len(entries) == 1,
            "Expected exactly one recovered output at the reconfirmed tip")
    coin = entries[0]
    require(coin["txid"] == txid and coin["amount"] == "1.25000000" and coin["height"] == view["height"] and
            coin["mature_next_block"] and not coin["reserved"] and not coin["coinbase"],
            "Selected output does not match the reconfirmed payment")
    outpoint = {"txid": txid, "index": coin["index"]}

    # The fixture issued receive index zero exactly once and issued no change.
    # Resuming uses these known bounds, not addresses inferred from the scan.
    resumed = observer.report("hd-resume-issuance", restored, 1, 0, reference=True, secret=password)
    require(not resumed["issuance_suspended"] and resumed["receive_count"] == 1 and resumed["change_count"] == 0,
            "Working copy resumed with unexpected issuance bounds")
    destination = observer.node("owner-address", "c7" * 48, reference=True)
    signed = f"{observer.scratch}/recovered-spend.tx"
    receipt = observer.report("hd-create-payment", restored, destination, "1.249", "0.001", signed,
                              reference=True, secret=password)
    decoded = observer.execute(observer.as_operator(["python3", "-c", DECODE_INPUT, signed]))
    require(json.loads(decoded) == outpoint and receipt["input_count"] == 1 and
            receipt["amount"] == "1.24900000" and receipt["fee"] == "0.00100000",
            "Restored wallet signed a different payment or used extra inputs")

    spend_id = receipt["txid"]
    with connected(observer, sender, *ports) as endpoint:
        require(observer.node("relay", endpoint, signed, spend_id, reference=True) == spend_id,
                "Publisher did not acknowledge the signed spend")
    require(sender.report("transaction-status", spend_id)["status"] == "pending",
            "Publisher did not retain the spend after restart")
    confirmed = mine(sender, view, 1, miner_address)
    require(sender.report("transaction-status", spend_id)["status"] == "confirmed" and
            sender.report("watch-utxos", 2, payee)["entries"] == [],
            "Publisher did not confirm consumption of the recovered output")
    with connected(observer, sender, *ports) as endpoint:
        require(same_view(confirmed, bootstrap(observer, endpoint)), "Observer did not verify the confirmed spend")
    digest = block_payment_digest(observer, confirmed["tip"], signed, "restored-spend-confirmation")
    require(observer.report("watch-utxos", 2, payee)["entries"] == [],
            "Observer still reports the spent output")
    return {"outpoint": outpoint, "value_test_cup": coin["amount"], "reconfirmed_block": view["tip"],
            "receive_bound": 1, "change_bound": 0, "input_count": 1, "accepted_txid": spend_id,
            "signed_sha256": digest, "spend_confirmation": confirmed["tip"],
            "spend_height": confirmed["height"], "original_outpoint_spent": True}


def port(value):
    number = int(value)
    if not 1024 <= number <= 65535:
        raise argparse.ArgumentTypeError("use an unprivileged TCP port in 1024..65535")
    return number


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--ssh-program", default="ssh", help="SSH executable for authorized hosts")
    parser.add_argument("--ssh-config", type=Path, help="optional SSH configuration with both host aliases")
    observer_role = parser.add_mutually_exclusive_group(required=True)
    observer_role.add_argument("--observer", help="SSH target receiving the competing branch")
    observer_role.add_argument("--local-observer", action="store_true", help="run the observer on this Linux host")
    parser.add_argument("--observer-binary", required=True, help="absolute node binary path on the observer")
    parser.add_argument("--observer-user", help="unprivileged Linux user for the observer when SSH uses root")
    parser.add_argument("--publisher", required=True, help="SSH target serving the competing branch")
    parser.add_argument("--publisher-user", help="unprivileged Linux user for the publisher when SSH uses root")
    parser.add_argument("--publisher-binary", required=True, help="absolute node binary path on the publisher")
    parser.add_argument("--sha256", required=True, help="independently verified SHA-256 of both node binaries")
    parser.add_argument("--seed", required=True, help="public testnet endpoint used only before creating forks")
    parser.add_argument("--listener-port", type=port, default=39461, help="publisher loopback listener")
    parser.add_argument("--forwarded-port", type=port, default=39462, help="observer loopback SSH forward")
    parser.add_argument("--observer-branch-state", action="store_true",
                        help="use disk-selected state and indexed chain metadata on the observer")
    parser.add_argument("--signed-payment", action="store_true",
                        help="exercise a signed payment and recovery on private forks after bootstrap")
    parser.add_argument("--spend-restored-payment", action="store_true",
                        help="resume a restored working copy and spend the recovered output on the isolated fork")
    args = parser.parse_args()
    if args.spend_restored_payment and not args.signed_payment:
        parser.error("--spend-restored-payment requires --signed-payment")
    if not re.fullmatch(r"[0-9a-f]{64}", args.sha256) or not all(
            value.startswith("/") for value in (args.observer_binary, args.publisher_binary)):
        parser.error("use a lowercase SHA-256 digest and absolute Linux binary paths")
    if args.local_observer and (not sys.platform.startswith("linux") or args.observer_user):
        parser.error("a local observer requires an unprivileged Linux controller")
    if (args.observer == args.publisher or
            args.seed in (f"127.0.0.1:{args.forwarded_port}", f"127.0.0.1:{args.listener_port}")):
        parser.error("use separate hosts and a public seed distinct from the lab endpoints")
    ssh = (args.ssh_program, "-T", "-a", "-o", "BatchMode=yes", "-o", "StrictHostKeyChecking=yes",
           "-o", "ExitOnForwardFailure=yes", "-o", "ConnectTimeout=10",
           *(("-F", str(args.ssh_config.resolve(strict=True))) if args.ssh_config else ()))

    started = datetime.now(timezone.utc)
    ports = (args.forwarded_port, args.listener_port)
    payment = None
    with ExitStack() as scratch:
        observer = scratch.enter_context(prepare_local(args.observer_binary, args.sha256) if args.local_observer else
                                         prepare(ssh, args.observer, args.observer_binary,
                                                 args.sha256, args.observer_user))
        sender = scratch.enter_context(prepare(ssh, args.publisher, args.publisher_binary,
                                               args.sha256, args.publisher_user))
        require(observer.execute(["cat", "/proc/sys/kernel/random/boot_id"]) !=
                sender.execute(["cat", "/proc/sys/kernel/random/boot_id"]),
                "Use different Linux hosts for the observer and publisher")
        public = common = bootstrap(observer, args.seed)
        require(same_view(public, bootstrap(sender, args.seed)), "The seed moved during bootstrap")
        if args.observer_branch_state:
            require(same_view(common, observer.report("enable-branch-state")), "Branch storage changed the tip")
            observer.state_options = ("--disk-selected-state", "--indexed-chain-metadata")
        observer_reward = observer.node("owner-address", "a5" * 48, reference=True)
        sender_reward = sender.node("owner-address", "b6" * 48, reference=True)
        if args.signed_payment:
            common, txid, payee, signed, backup, backup_digest, restored, password = prepare_payment(
                observer, sender, public, ports, observer_reward)
            payment_state(observer, txid, payee, common, "pending")
        losing = mine(observer, common, 2, observer_reward)
        if args.signed_payment:
            first_confirmation = payment_state(observer, txid, payee, losing, "confirmed", height=common["height"] + 1)
            signed_digest = block_payment_digest(observer, first_confirmation, signed, "losing-confirmation")
        winning = mine(sender, common, 3, sender_reward)
        if args.signed_payment:
            payment_state(sender, txid, payee, winning, "unknown")
        require(winning["tip"] != losing["tip"] and int(winning["chainwork"], 16) > int(losing["chainwork"], 16),
                "Competing branch did not have greater verified work")
        passes = []
        with connected(observer, sender, *ports) as endpoint:
            for _ in range(8):
                received = observer.report("sync", endpoint, "--max-blocks", 1, "--max-bytes", 16777216,
                                           "--max-time-ms", 10000)
                verified = observer.report("verify")
                require(received["height"] == verified["height"] and 0 <= received["new_blocks"] <= 1,
                        "Observer exceeded its block limit or could not verify its reopened state")
                passes.append({"sync": received, "verified": {key: verified[key] for key in VIEW_FIELDS}})
                if received["stop"] == "complete":
                    break
                require(received["new_blocks"] == 1, "Fork synchronization stalled")
            else:
                raise RuntimeError("Fork synchronization exceeded eight passes")
        selected = observer.report("verify")
        require(same_view(selected, winning), "Observer did not select the higher-work branch")
        require(selected["indexed_chain_metadata"] == args.observer_branch_state,
                "Verification did not use the requested chain metadata mode")
        require(sum(entry["sync"]["new_blocks"] for entry in passes) == 3 and len(passes) >= 3,
                "Expected to resume download across three newly accepted blocks")
        require(selected["stored_blocks"] == common["stored_blocks"] + 5,
                "Verified storage did not retain both branches")
        if args.signed_payment:
            payment_state(observer, txid, payee, selected, "pending")
            scan_backup(observer, restored, password, payee, selected, False)
        require(same_view(selected, observer.report("reindex", reference=True)),
                "Reindex changed the selected view")
        reopened = observer.report("verify")
        require(same_view(selected, reopened) and selected["stored_blocks"] == reopened["stored_blocks"],
                "Post-reindex verification changed the selected view or stored block count")
        if args.signed_payment:
            payment_state(observer, txid, payee, reopened, "pending")
            reconfirmed = mine(observer, reopened, 1, observer_reward)
            second_confirmation = payment_state(observer, txid, payee, reconfirmed, "confirmed",
                                                height=reconfirmed["height"])
            require(second_confirmation == reconfirmed["tip"] and second_confirmation != first_confirmation and
                    block_payment_digest(observer, second_confirmation, signed, "new-confirmation") == signed_digest,
                    "Reconfirmation did not preserve the original signed transaction bytes")
            with connected(sender, observer, *ports) as endpoint:
                require(same_view(reconfirmed, bootstrap(sender, endpoint)),
                        "Publisher did not select the reconfirming block")
            payment_state(sender, txid, payee, reconfirmed, "confirmed", height=reconfirmed["height"])
            scan_digest = scan_backup(observer, restored, password, payee, reconfirmed, True)
            payment = {"txid": txid, "signed_sha256": signed_digest, "amount_test_cup": "1.25000000",
                       "fee_test_cup": "0.00100000", "public": public,
                       "first_confirmation": first_confirmation,
                       "pending_after_reindex": True, "reconfirmed": reconfirmed,
                       "suspended_backup_verified": True}
            if args.spend_restored_payment:
                spend = spend_recovered(observer, sender, ports, reconfirmed, txid, payee, restored,
                                        password, sender_reward)
                require(file_digest(observer, backup) == backup_digest, "Original encrypted backup changed")
                spend.update(backup_sha256=backup_digest, suspended_copy_scan_sha256=scan_digest)
                payment["restored_spend"] = spend
    report = {"network": PROFILE, "started_utc": started.isoformat(timespec="seconds"),
              "finished_utc": datetime.now(timezone.utc).isoformat(timespec="seconds"),
              "transport": "loopback TCP forwarded through SSH",
              "binary_sha256": args.sha256, "observer_branch_state": args.observer_branch_state,
              "common": common, "losing": losing, "winning": winning,
              "passes": passes, "selected": selected, "reindex_verified": True}
    if payment is not None:
        report["payment"] = payment
    print(json.dumps(report, indent=2))


if __name__ == "__main__":
    main()
