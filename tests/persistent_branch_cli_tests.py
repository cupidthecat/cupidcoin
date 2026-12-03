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
        roots = db.execute("SELECT count(*) FROM branch_roots").fetchone()[0] if version == 3 else 0
        return version, roots


with tempfile.TemporaryDirectory(prefix="cupid-persistent-branch-cli-") as temporary:
    missing = Path(temporary) / "missing"
    invoke(missing, "enable-branch-state", "unexpected", success=False)
    assert not missing.exists(), "invalid activation must not initialize a directory"
    directory = Path(temporary) / "node"
    owner = invoke(directory, "owner-address", "a5" * 48)
    initial = json.loads(invoke(directory, "mine", 3, owner))
    assert schema(directory) == (2, 0)
    invoke(directory, "enable-branch-state", "unexpected", success=False)
    assert schema(directory) == (2, 0)
    assert json.loads(invoke(directory, "enable-branch-state")) == initial
    assert schema(directory) == (3, 3)
    assert json.loads(invoke(directory, "enable-branch-state")) == initial
    assert json.loads(invoke(directory, "info")) == initial
    extended = json.loads(invoke(directory, "mine", 2, owner))
    assert extended["height"] == 5 and schema(directory) == (3, 5)
    assert json.loads(invoke(directory, "verify")) == extended
    assert json.loads(invoke(directory, "reindex")) == extended
    assert schema(directory) == (3, 5)
    assert json.loads(invoke(directory, "verify")) == extended
print("persistent branch CLI activation, reopen, import, verify and reindex passed")
