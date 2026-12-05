"""Activate and reopen the authenticated branch format through the node CLI."""
import json
from contextlib import closing
from pathlib import Path
import sqlite3
import subprocess
import sys
import tempfile


binary = Path(sys.argv[1]).resolve(strict=True)


def invoke(directory, *args, success=True):
    result = subprocess.run(
        [str(binary), "--network", "private-test", "--datadir", str(directory), *map(str, args)],
        capture_output=True, text=True, timeout=60,
    )
    if (result.returncode == 0) != success:
        raise AssertionError(f"{args}: {result.returncode}: {result.stderr}")
    return result.stdout.strip()


def schema(directory):
    with closing(sqlite3.connect(directory / "chainstate.sqlite")) as db:
        version = db.execute("PRAGMA user_version").fetchone()[0]
        roots = db.execute("SELECT count(*) FROM branch_roots").fetchone()[0] if version in (3, 4) else 0
        return version, roots


with tempfile.TemporaryDirectory(prefix="cupid-persistent-branch-cli-") as temporary:
    missing = Path(temporary) / "missing"
    invoke(missing, "enable-branch-state", "unexpected", success=False)
    assert not missing.exists(), "invalid activation must not initialize a directory"
    invoke(missing, "collect-branch-garbage", "unexpected", success=False)
    invoke(missing, "collect-branch-garbage", 0, success=False)
    invoke(missing, "collect-branch-garbage", 100001, success=False)
    invoke(missing, "collect-branch-garbage", success=False)
    invoke(missing, "--disk-selected-state", "info", success=False)
    invoke(missing, "enable-block-metadata", success=False)
    invoke(missing, "enable-block-metadata", "unexpected", success=False)
    assert not missing.exists(), "collection must not initialize a directory"
    directory = Path(temporary) / "node"
    owner = invoke(directory, "owner-address", "a5" * 48)
    initial = json.loads(invoke(directory, "mine", 3, owner))
    assert schema(directory) == (2, 0)
    invoke(directory, "enable-block-metadata", success=False)
    assert schema(directory) == (2, 0)
    invoke(directory, "--disk-selected-state", "info", success=False)
    assert schema(directory) == (2, 0), "experimental mode must not activate branch state"
    invoke(directory, "collect-branch-garbage", success=False)
    assert schema(directory) == (2, 0)
    invoke(directory, "enable-branch-state", "unexpected", success=False)
    assert schema(directory) == (2, 0)
    assert json.loads(invoke(directory, "enable-branch-state")) == initial
    assert schema(directory) == (3, 3)
    assert json.loads(invoke(directory, "enable-branch-state")) == initial
    assert json.loads(invoke(directory, "info")) == initial
    assert json.loads(invoke(directory, "--disk-selected-state", "info")) == initial
    invoke(directory, "--disk-selected-state", "--disk-selected-state", "info", success=False)
    invoke(directory, "--disk-selected-state", "reindex", success=False)
    extended = json.loads(invoke(directory, "--disk-selected-state", "mine", 2, owner))
    assert extended["height"] == 5 and schema(directory) == (3, 5)
    assert json.loads(invoke(directory, "--disk-selected-state", "verify")) == extended
    assert json.loads(invoke(directory, "verify")) == extended
    with closing(sqlite3.connect(directory / "chainstate.sqlite")) as db:
        original = db.execute("SELECT count(*) FROM branch_nodes").fetchone()[0]
        # An unreferenced row with valid SQL field widths may still contain junk.
        db.execute("INSERT INTO branch_nodes VALUES(?,?)", (b"\xff" * 48, b"\x00" * 54))
        db.execute("INSERT INTO branch_nodes VALUES(?,?)", (b"\xfe" * 48, b"\x00" * 54))
        db.commit()
    assert json.loads(invoke(directory, "--disk-selected-state", "--indexed-chain-metadata",
                             "collect-branch-garbage", 1)) == {
        "roots_verified": 5, "nodes_retained": original, "nodes_removed": 1, "unreachable_remaining": 1,
    }
    # Reopen between batches, with a different valid history generation.
    extended = json.loads(invoke(directory, "mine", 1, owner))
    with closing(sqlite3.connect(directory / "chainstate.sqlite")) as db:
        reachable = db.execute("SELECT count(*) FROM branch_nodes").fetchone()[0] - 1
    assert json.loads(invoke(directory, "--disk-selected-state", "collect-branch-garbage", 1)) == {
        "roots_verified": 6, "nodes_retained": reachable, "nodes_removed": 1, "unreachable_remaining": 0,
    }
    assert json.loads(invoke(directory, "collect-branch-garbage")) == {
        "roots_verified": 6, "nodes_retained": reachable, "nodes_removed": 0,
    }
    assert json.loads(invoke(directory, "info")) == extended
    assert schema(directory) == (3, 6)
    assert json.loads(invoke(directory, "reindex")) == extended
    assert schema(directory) == (3, 6)
    assert json.loads(invoke(directory, "verify")) == extended
    invoke(directory, "enable-block-metadata", "unexpected", success=False)
    invoke(directory, "--disk-selected-state", "enable-block-metadata", success=False)
    assert schema(directory) == (3, 6)
    assert json.loads(invoke(directory, "enable-block-metadata")) == extended
    assert schema(directory) == (4, 6)
    assert json.loads(invoke(directory, "enable-block-metadata")) == extended
    assert json.loads(invoke(directory, "--disk-selected-state", "verify")) == extended
    upgraded = json.loads(invoke(directory, "mine", 1, owner))
    assert schema(directory) == (4, 7)
    assert json.loads(invoke(directory, "reindex")) == upgraded
    with closing(sqlite3.connect(directory / "chainstate.sqlite")) as db:
        assert db.execute("SELECT count(*) FROM block_metadata").fetchone() == (7,)
    assert json.loads(invoke(directory, "verify")) == upgraded
print("persistent branch and durable block metadata CLI activation, reopen, verification, collection and reindex passed")
