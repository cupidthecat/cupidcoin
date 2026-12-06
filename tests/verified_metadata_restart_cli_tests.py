"""Exercise explicit, independently bound metadata reuse in the node CLI."""
from contextlib import closing
import hashlib
import json
import os
from pathlib import Path
import select
import shutil
import signal
import socket
import sqlite3
import stat
import struct
import subprocess
import sys
import tempfile

binary = Path(sys.argv[1]).resolve(strict=True)
indexed = ["--indexed-chain-metadata", "--disk-selected-state"]
limit = [10000, 10000000]


def command(directory, *args, network="private-test"):
    return [str(binary), "--network", network, "--datadir", str(directory),
            *map(str, args)]


def invoke(directory, *args, success=True, network="private-test"):
    result = subprocess.run(command(directory, *args, network=network),
                            capture_output=True, text=True, timeout=60)
    assert (result.returncode == 0) == success, (args, result.stdout, result.stderr)
    if not success:
        assert not result.stdout.strip(), (args, result.stdout)
    return result.stdout.strip()


def state(directory, *args):
    return json.loads(invoke(directory, *args))


def rows(directory):
    with closing(sqlite3.connect(directory / "chainstate.sqlite")) as db:
        names = db.execute("SELECT name FROM sqlite_master WHERE type='table' ORDER BY name").fetchall()
        return [(name, db.execute('SELECT * FROM "' + name.replace('"', '""') + '"').fetchall())
                for (name,) in names]


def export(directory, artifact, descriptor):
    digest = invoke(directory, "export-metadata-restart", artifact, descriptor, *limit)
    data = descriptor.read_bytes()
    tag = b"CupidCoin/restart-cache-descriptor/v1"
    assert len(data) == 640 and data[:8] == b"CPRCDS01"
    assert digest == hashlib.sha3_384(struct.pack("<I", len(tag)) + tag + data).hexdigest()
    artifact_data = artifact.read_bytes()
    assert artifact_data[:8] == b"CPMDSH01"
    for path in (artifact, descriptor):
        assert stat.S_IMODE(path.stat().st_mode) == 0o600
    return digest, struct.unpack_from("<Q", artifact_data, 504)[0]


def options(artifact, descriptor, digest, limits=limit):
    return [*indexed, "--verified-metadata-restart", artifact, descriptor, digest, *limits]


def imported_state(directory, flags, expected, nodes, action="info"):
    actual = state(directory, *flags, action)
    assert actual.pop("metadata_nodes_imported") == nodes > 0
    assert actual == expected


with tempfile.TemporaryDirectory(prefix="cupid-restart-cli-") as temporary:
    root = Path(temporary)
    missing = root / "missing"
    node = root / "node"
    cache = root / "cache.bin"
    descriptor = root / "descriptor.bin"
    owner = invoke(missing, "owner-address", "a5" * 48)
    invoke(missing, "export-metadata-restart", cache, descriptor, *limit, success=False)
    invoke(missing, *options(cache, descriptor, "0" * 96), "info", success=False)
    assert not missing.exists() and not cache.exists() and not descriptor.exists()
    state(node, "mine", 3, owner)
    invoke(node, "export-metadata-restart", cache, descriptor, *limit, success=False)
    assert not cache.exists() and not descriptor.exists()
    state(node, "enable-branch-state")
    ordinary = state(node, *indexed, "info")
    before = rows(node)
    digest, nodes = export(node, cache, descriptor)
    flags = options(cache, descriptor, digest)
    original = (cache.read_bytes(), descriptor.read_bytes())
    assert nodes > 0
    imported_state(node, flags, ordinary, nodes)
    imported_state(node, flags, ordinary, nodes, "verify")
    for args in (("balance", owner), ("watch-balance", owner), ("restart-anchor",)):
        assert invoke(node, *flags, *args) == invoke(node, *indexed, *args)
    assert rows(node) == before
    invoke(node, "export-metadata-restart", cache, descriptor, *limit, success=False)
    fresh = root / "fresh"
    for artifact, desc in ((fresh, descriptor), (fresh, fresh),
                           (node / "inside", fresh), (fresh, node / "inside")):
        invoke(node, "export-metadata-restart", artifact, desc, *limit, success=False)
        assert not fresh.exists() and not (node / "inside").exists()
    alias = root / "alias"
    alias.symlink_to(node, target_is_directory=True)
    invoke(node, "export-metadata-restart", alias / "inside", fresh, *limit, success=False)
    assert not (node / "inside").exists()
    link = root / "cache-link"
    link.symlink_to(cache)
    descriptor_link = root / "descriptor-link"
    descriptor_link.symlink_to(descriptor)
    damaged = root / "damaged.bin"
    damaged.write_bytes(original[0][:-1])
    for bad in (
        options(cache, descriptor, "0" * 96),
        options(cache, descriptor, digest, [1, limit[1]]),
        options(cache, descriptor, digest, [limit[0], len(original[0]) - 1]),
        options(cache, descriptor, digest, [0, limit[1]]),
        options(fresh, descriptor, digest),
        options(damaged, descriptor, digest),
        options(link, descriptor, digest),
        options(cache, descriptor_link, digest),
        flags[2:],
        flags + ["--restart-anchor", invoke(node, "restart-anchor")],
        flags + ["--allow-omitted-bodies"],
        flags + flags[2:],
        indexed + ["--verified-metadata-restart", cache],
    ):
        invoke(node, *bad, "info", success=False)
        assert rows(node) == before
    invoke(node, *flags, "reindex", success=False)
    invoke(node, *flags, "info", network="regtest", success=False)
    assert original == (cache.read_bytes(), descriptor.read_bytes())

    # Exercise the long-lived production run path and query its selected state.
    with socket.socket() as probe:
        probe.bind(("127.0.0.1", 0))
        address = f"127.0.0.1:{probe.getsockname()[1]}"
    service = subprocess.Popen(command(node, *flags, "run", "--listen", address, "--local-rpc"),
                               stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    try:
        assert select.select([service.stdout], [], [], 30)[0], "runtime did not become ready"
        ready = service.stdout.readline().decode().strip()
        assert ready == "Running private-test peer service with 1 listener(s) and 0 configured peer(s)", ready
        rpc = state(node, "rpc-info")
        assert rpc["tip"] == ordinary["tip"] and rpc["tip_height"] == 3
        service.send_signal(signal.SIGTERM)
        output, error = service.communicate(timeout=20)
        assert service.returncode == 0, error
        final = json.loads(output.decode().splitlines()[-1])
        assert final.pop("metadata_nodes_imported") == nodes and final == ordinary
    finally:
        if service.poll() is None:
            service.kill()
            service.communicate(timeout=10)

    old = root / "old-node"
    shutil.copytree(node, old)
    advanced = state(node, *flags, "mine", 1, owner)
    assert advanced["height"] == 4 and advanced["metadata_nodes_imported"] == nodes
    invoke(node, *flags, "info", success=False)
    assert state(node, "verify")["tip"] == advanced["tip"]
    latest_cache, latest_descriptor = root / "latest-cache", root / "latest-descriptor"
    latest_digest, latest_nodes = export(node, latest_cache, latest_descriptor)
    latest = options(latest_cache, latest_descriptor, latest_digest)
    imported_state(node, latest, state(node, *indexed, "info"), latest_nodes)
    invoke(old, *latest, "info", success=False)
    imported_state(old, flags, ordinary, nodes)
    assert original == (cache.read_bytes(), descriptor.read_bytes())
    assert "metadata_nodes_imported" not in state(node, "info")

    # Later primary formats are supported by the ordinary node but not by
    # the version-one descriptor. Reject them even with a matching tip.
    for schema, migration in ((4, "enable-block-metadata"),
                              (5, "separate-block-bodies"),
                              (6, "enable-undo-omissions")):
        state(node, migration)
        with closing(sqlite3.connect(node / "chainstate.sqlite")) as db:
            assert db.execute("PRAGMA user_version").fetchone() == (schema,)
        snapshot = rows(node)
        invoke(node, *latest, "info", success=False)
        new_artifact = root / f"schema-{schema}-artifact"
        new_descriptor = root / f"schema-{schema}-descriptor"
        invoke(node, "export-metadata-restart", new_artifact, new_descriptor, *limit, success=False)
        assert not new_artifact.exists() and not new_descriptor.exists()
        assert rows(node) == snapshot
        assert state(node, "verify")["tip"] == advanced["tip"]

print("verified metadata restart: CLI export, independent digest, import, runtime and recovery passed")
