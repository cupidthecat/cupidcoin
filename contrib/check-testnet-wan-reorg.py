#!/usr/bin/env python3
"""Check a testnet reorganization across two SSH hosts using disposable state."""

import argparse
from collections import deque
from contextlib import ExitStack, contextmanager
from dataclasses import dataclass
from datetime import datetime, timezone
import json
from pathlib import Path
from queue import Empty, Queue
import re
import shlex
import socket
import subprocess
import sys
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
        result = subprocess.run(json.loads(line), stdin=subprocess.DEVNULL,
                                capture_output=True, text=True, encoding="utf-8",
                                errors="replace", timeout=40)
        response = {"status": result.returncode, "output": result.stdout, "error": result.stderr}
    except (OSError, subprocess.TimeoutExpired) as error:
        response = {"status": -1, "output": "", "error": str(error)}
    print(json.dumps(response), flush=True)
"""


def require(condition, message):
    if not condition:
        raise RuntimeError(message)


@dataclass
class Remote:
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

    def execute(self, command):
        try:
            self.worker.stdin.write(json.dumps(command) + "\n")
            self.worker.stdin.flush()
        except OSError as error:
            raise RuntimeError(f"{self.host}: SSH worker disconnected") from error
        reply = self.response(45)
        require(reply["status"] == 0,
                f"{self.host}: {command[0]} exited {reply['status']}: {reply['error'].strip()}")
        return reply["output"].strip()

    def node(self, *args, reference=False):
        options = () if reference else self.state_options
        return self.execute(self.as_operator(["timeout", "35s", self.binary, "--network", PROFILE,
                                             "--datadir", self.scratch, *options, *map(str, args)]))

    def report(self, *args, reference=False):
        return json.loads(self.node(*args, reference=reference))


def open_ssh(remote, command, forwarding=()):
    return subprocess.Popen(remote.ssh_command(command, forwarding),
                            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                            text=True, encoding="utf-8", errors="replace")


@contextmanager
def prepare(ssh, host, binary, digest, run_as=None):
    remote = Remote(ssh, host, binary, run_as=run_as, replies=Queue(), errors=deque(maxlen=20))
    with open_ssh(remote, ["python3", "-u", "-c", REMOTE_WORKER]) as process:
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
def forwarding_session(remote, command, forwarding, readiness, stopped=None):
    with open_ssh(remote, command, forwarding) as process:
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
def connected(observer, sender, forwarded_port, listener_port):
    with socket.socket() as reservation:
        reservation.bind(("127.0.0.1", 0))
        local_port = reservation.getsockname()[1]
    reverse = ("-R", f"127.0.0.1:{forwarded_port}:127.0.0.1:{local_port}")
    ready = "Reverse forward ready"
    with forwarding_session(observer, ["bash", "-c", f"echo '{ready}'; read -r stop || true"], reverse, ready):
        # Check the effective bind before any private fork can reach the forward.
        listeners = observer.execute(["ss", "-ltnH", "sport", "=", f":{forwarded_port}"]).splitlines()
        require(len(listeners) == 1 and listeners[0].split()[3] == f"127.0.0.1:{forwarded_port}",
                "Reverse SSH forward did not bind exclusively to IPv4 loopback")
        local = ("-L", f"127.0.0.1:{local_port}:127.0.0.1:{listener_port}")
        node = shlex.join(["timeout", "--preserve-status", "150s", sender.binary, "--network", PROFILE,
                           "--datadir", sender.scratch, "run", "--listen", f"127.0.0.1:{listener_port}"])
        command = ["bash", "-c", f"""
{node} &
pid=$!
trap 'kill -TERM "$pid" 2>/dev/null || true' EXIT
read -r stop || true
kill -TERM "$pid" 2>/dev/null || true
wait "$pid"
"""]
        with forwarding_session(sender, command, local,
                                f"Running {PROFILE} peer service with 1 listener(s) and 0 configured peer(s)",
                                f"Stopped {PROFILE} peer service"):
            yield f"127.0.0.1:{forwarded_port}"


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


def mine(remote, parent, count, coinbase_owner):
    address = remote.node("owner-address", coinbase_owner * 48, reference=True)
    mined = remote.report("mine", count, address)
    verified = remote.report("verify")
    require(same_view(mined, verified) and verified["height"] == parent["height"] + count,
            f"{remote.host}: fork did not verify at the expected height")
    anchors = remote.report("chain-anchors", verified["tip"], parent["height"], reference=True)
    require(anchors["anchors"] == [{"height": parent["height"], "hash": parent["tip"]}],
            f"{remote.host}: fork does not descend from the common tip")
    return verified


def port(value):
    number = int(value)
    if not 1024 <= number <= 65535:
        raise argparse.ArgumentTypeError("use an unprivileged TCP port in 1024..65535")
    return number


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--ssh-config", type=Path, help="optional SSH configuration with both host aliases")
    parser.add_argument("--observer", required=True, help="SSH target receiving the competing branch")
    parser.add_argument("--observer-binary", required=True, help="absolute node binary path on the observer")
    parser.add_argument("--observer-user", help="unprivileged Linux user for the observer when SSH uses root")
    parser.add_argument("--publisher", required=True, help="unprivileged SSH target serving the competing branch")
    parser.add_argument("--publisher-binary", required=True, help="absolute node binary path on the publisher")
    parser.add_argument("--sha256", required=True, help="independently verified SHA-256 of both node binaries")
    parser.add_argument("--seed", required=True, help="public testnet endpoint used only before creating forks")
    parser.add_argument("--listener-port", type=port, default=39461, help="publisher loopback listener")
    parser.add_argument("--forwarded-port", type=port, default=39462, help="observer loopback SSH forward")
    parser.add_argument("--observer-branch-state", action="store_true",
                        help="use disk-selected state and indexed chain metadata on the observer")
    args = parser.parse_args()
    if not re.fullmatch(r"[0-9a-f]{64}", args.sha256) or not all(
            value.startswith("/") for value in (args.observer_binary, args.publisher_binary)):
        parser.error("use a lowercase SHA-256 digest and absolute Linux binary paths")
    if (args.observer == args.publisher or args.seed in (f"127.0.0.1:{args.forwarded_port}",
                                                         f"127.0.0.1:{args.listener_port}")):
        parser.error("use separate SSH hosts and a public seed distinct from the lab endpoints")
    ssh = ("ssh", "-T", "-a", "-o", "BatchMode=yes", "-o", "StrictHostKeyChecking=yes",
           "-o", "ExitOnForwardFailure=yes", "-o", "ConnectTimeout=10",
           *(("-F", str(args.ssh_config.resolve(strict=True))) if args.ssh_config else ()))

    started = datetime.now(timezone.utc)
    with ExitStack() as scratch:
        observer = scratch.enter_context(prepare(ssh, args.observer, args.observer_binary,
                                                args.sha256, args.observer_user))
        sender = scratch.enter_context(prepare(ssh, args.publisher, args.publisher_binary, args.sha256))
        require(observer.execute(["cat", "/proc/sys/kernel/random/boot_id"]) !=
                sender.execute(["cat", "/proc/sys/kernel/random/boot_id"]),
                "Use different Linux hosts for the observer and publisher")
        common = bootstrap(observer, args.seed)
        require(same_view(common, bootstrap(sender, args.seed)), "The seed moved during bootstrap")
        if args.observer_branch_state:
            require(same_view(common, observer.report("enable-branch-state")), "Branch storage changed the tip")
            observer.state_options = ("--disk-selected-state", "--indexed-chain-metadata")
        losing = mine(observer, common, 2, "a5")
        winning = mine(sender, common, 3, "b6")
        require(winning["tip"] != losing["tip"] and int(winning["chainwork"], 16) > int(losing["chainwork"], 16),
                "Competing branch did not have greater verified work")
        passes = []
        with connected(observer, sender, args.forwarded_port, args.listener_port) as endpoint:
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
        require(same_view(selected, observer.report("reindex", reference=True)),
                "Reindex changed the selected view")
        reopened = observer.report("verify")
        require(same_view(selected, reopened) and selected["stored_blocks"] == reopened["stored_blocks"],
                "Post-reindex verification changed the selected view or stored block count")
    report = {"network": PROFILE, "started_utc": started.isoformat(timespec="seconds"),
              "finished_utc": datetime.now(timezone.utc).isoformat(timespec="seconds"),
              "transport": "loopback TCP forwarded through SSH",
              "binary_sha256": args.sha256, "observer_branch_state": args.observer_branch_state,
              "common": common, "losing": losing, "winning": winning,
              "passes": passes, "selected": selected, "reindex_verified": True}
    print(json.dumps(report, indent=2))


if __name__ == "__main__":
    main()
