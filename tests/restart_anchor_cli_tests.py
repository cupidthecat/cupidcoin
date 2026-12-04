"""Exercise explicit local restart commitments through the actual node CLI."""
import hashlib
import json
from pathlib import Path
import sqlite3
import struct
import subprocess
import sys
import tempfile


binary = Path(sys.argv[1]).resolve(strict=True)


def independent_anchor(directory):
    def tagged(tag, payload):
        name = tag.encode("ascii")
        return hashlib.sha3_384(struct.pack("<I", len(name)) + name + payload).digest()

    with sqlite3.connect(directory / "chainstate.sqlite") as db:
        metadata = dict(db.execute("SELECT key,value FROM metadata"))
        digest = tagged("CupidCoin/restart-prefix/start/v1", metadata["parameters"] + metadata["genesis"])
        rows = db.execute("SELECT id,body,body_hash,work,undo,state_hash,root FROM blocks "
                          "JOIN branch_roots ON id=block_id ORDER BY arrival")
        count = 0
        for identifier, body, body_hash, work, undo, undo_hash, root in rows:
            spent = struct.unpack_from("<I", undo, 4)[0]
            created = struct.unpack_from("<I", undo, 8 + spent * 119)[0]
            history = struct.unpack_from("<I", undo, 12 + (spent + created) * 119)[0]
            digest = tagged("CupidCoin/restart-prefix/record/v1", digest + identifier + body[:132] +
                            body_hash + work + undo_hash + struct.pack("<Q", spent + created + history) + root)
            count += 1
        digest = tagged("CupidCoin/restart-prefix/end/v1", digest + struct.pack("<Q", count) + metadata["tip"])
    return f"{count}:{digest.hex()}"


def invoke(directory, *args, success=True, anchor=None):
    options = ["--network", "private-test", "--datadir", str(directory)]
    if anchor is not None:
        options += ["--restart-anchor", anchor]
    result = subprocess.run([str(binary), *options, *map(str, args)],
                            capture_output=True, text=True, timeout=60)
    assert (result.returncode == 0) == success, (args, result.stderr)
    return result.stdout.strip()


with tempfile.TemporaryDirectory(prefix="cupid-restart-anchor-cli-") as temporary:
    directory = Path(temporary) / "node"
    owner = invoke(directory, "owner-address", "a5" * 48)
    invoke(directory, "restart-anchor", success=False)
    assert not directory.exists()
    invoke(directory, "mine", 3, owner)
    invoke(directory, "restart-anchor", success=False)
    initial = json.loads(invoke(directory, "enable-branch-state"))
    anchor = invoke(directory, "restart-anchor")
    assert anchor == independent_anchor(directory)
    count, digest = anchor.split(":")
    assert count == "3" and len(bytes.fromhex(digest)) == 48
    assert json.loads(invoke(directory, "info", anchor=anchor)) == initial
    assert json.loads(invoke(directory, "--disk-selected-state", "info", anchor=anchor)) == initial
    extended = json.loads(invoke(directory, "mine", 2, owner, anchor=anchor))
    assert extended["height"] == 5
    assert json.loads(invoke(directory, "verify", anchor=anchor)) == extended
    assert json.loads(invoke(directory, "--disk-selected-state", "verify", anchor=anchor)) == extended
    latest = invoke(directory, "restart-anchor", anchor=anchor)
    assert latest.startswith("5:") and latest == invoke(directory, "restart-anchor")
    assert latest == independent_anchor(directory)
    # Collection must preserve an independently retained commitment while
    # checking both the prefix and the newly validated suffix.
    with sqlite3.connect(directory / "chainstate.sqlite") as db:
        db.execute("INSERT INTO branch_nodes VALUES(?,?)", (bytes([0x81]) * 48, bytes(54)))
    collected = json.loads(invoke(directory, "collect-branch-garbage", anchor=anchor))
    assert collected["nodes_removed"] == 1 and collected["roots_anchored"] == 3
    assert collected["roots_verified"] == 5
    assert invoke(directory, "restart-anchor", anchor=latest) == latest
    assert json.loads(invoke(directory, "verify", anchor=latest)) == extended
    for wrong in ("5:" + "00" * 48, "6:" + digest, "3:abcd", "-1:" + digest):
        invoke(directory, "info", anchor=wrong, success=False)
        invoke(directory, "collect-branch-garbage", anchor=wrong, success=False)
    invoke(directory, "reindex", anchor=latest, success=False)
    invoke(directory, "owner-address", "a5" * 48, anchor=latest, success=False)
    missing = Path(temporary) / "missing"
    invoke(missing, "info", anchor=latest, success=False)
    assert not missing.exists()
    assert json.loads(invoke(directory, "verify")) == extended
print("local restart anchor CLI: prefix, suffix, independent verification and argument rejection passed")
