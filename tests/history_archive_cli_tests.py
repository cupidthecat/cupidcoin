"""Offline archive commands bind profiles and never replace existing destinations."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile

core, archive = (str(Path(path).resolve()) for path in sys.argv[1:3])
checks = 0


def check(condition, label):
    global checks
    if not condition:
        raise AssertionError(label)
    checks += 1


def run(binary, *args, success=True):
    result = subprocess.run([binary, *map(str, args)], text=True,
                            capture_output=True, timeout=30)
    if (result.returncode == 0) != success:
        raise AssertionError(f"{args}: {result.returncode}: {result.stderr}")
    if not success:
        check(not result.stdout, "failure must not report success")
    return result.stdout.strip()


with tempfile.TemporaryDirectory(prefix="cupid-history-cli-") as name:
    root = Path(name)
    source, target, output = root / "source", root / "restored", root / "chain.archive"
    run(archive, "export", "regtest", source, output, success=False)
    check(not source.exists() and not output.exists(), "export cannot initialize missing source")
    owner = run(core, "--network", "regtest", "owner-address", "ab" * 48)
    info = json.loads(run(core, "--datadir", source, "mine", 3, owner))
    # Chain history does not depend on the separate, potentially damaged policy file.
    pending = source / "mempool.dat"
    pending.write_bytes(b"invalid pending policy")
    exported = json.loads(run(archive, "export", "regtest", source, output))
    check(exported["tip"] == info["tip"] and exported["block_records"] == 3 and
          exported["source_bound"], "export identifies complete source")
    check(pending.read_bytes() == b"invalid pending policy", "export does not load or rewrite pending file")
    commitment = exported["commitment"]
    original = output.read_bytes()
    unbound = json.loads(run(archive, "verify", "regtest", output))
    check(not unbound["source_bound"] and unbound["commitment"] == commitment,
          "self-contained verification reports no source binding")
    check(json.loads(run(archive, "verify", "regtest", output, commitment)) == exported,
          "expected commitment reproduces export identity")
    run(archive, "verify", "private-test", output, success=False)
    run(archive, "verify", "regtest", output, "00" * 48, success=False)
    run(archive, "restore", "regtest", output, target, success=False)
    run(archive, "restore", "regtest", output, target, "00" * 48, success=False)
    check(not target.exists(), "wrong or absent commitment cannot publish target")
    check(json.loads(run(archive, "restore", "regtest", output, target, commitment)) == exported,
          "restore publishes exact verified chain")
    restored = json.loads(run(core, "--datadir", target, "verify"))
    check(restored["tip"] == info["tip"] and restored["stored_blocks"] == 3,
          "ordinary node can fully verify restored history")
    run(archive, "restore", "regtest", output, target, commitment, success=False)
    run(archive, "export", "regtest", source, output, success=False)
    check(output.read_bytes() == original, "existing source archive is unchanged")
    for profile in ("private-test", "testnet-v1"):
        profile_source = root / profile
        profile_file = root / (profile + ".archive")
        profile_target = root / (profile + "-restored")
        run(core, "--network", profile, "--datadir", profile_source, "info")
        report = json.loads(run(archive, "export", profile, profile_source, profile_file))
        check(report["block_records"] == 0 and report["archive_bytes"] == 280,
              "genesis-only profile is representable")
        run(archive, "restore", profile, profile_file, profile_target, report["commitment"])
        check(json.loads(run(core, "--network", profile, "--datadir", profile_target, "verify"))["tip"]
              == report["tip"], "profile-specific genesis restored")
print(f"history archive CLI: {checks} checks passed")
