"""Exercise the verified x86 package and inspect the other downloaded packages."""
import argparse
import datetime
import hashlib
import json
from pathlib import Path
import subprocess
import sys
import tarfile
import tempfile

REVISION = "4d3ed9ecc194ddd6a1c82a69c311ee5115038c70"
EPOCH = 1796524149
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--packages-dir", type=Path, required=True,
                    help="verified downloads with node/, wallet/ and verified-packages.json")
parser.add_argument("--source-dir", type=Path, required=True,
                    help="clean candidate checkout")
parser.add_argument("--output-dir", type=Path, required=True,
                    help="new directory for this rerun's reports")
args = parser.parse_args()
ROOT = args.packages_dir.resolve()
SOURCE = args.source_dir.resolve()
OUTPUT = args.output_dir.resolve()
OUTPUT.mkdir(parents=True, exist_ok=False)
sys.path.insert(0, str(SOURCE / "contrib"))
from testnet_package import verify_package


def save(name, value):
    (OUTPUT / name).write_text(json.dumps(value, indent=2) + "\n", encoding="utf-8")


receipt = json.loads((ROOT / "verified-packages.json").read_text(encoding="utf-8"))
if receipt["source_revision"] != REVISION:
    raise RuntimeError("Unexpected signed-package receipt")
packages = {}
for subject in receipt["subjects"]:
    matches = [path for kind in ("node", "wallet") for path in (ROOT / kind).rglob(subject["file"])]
    if len(matches) != 1 or hashlib.sha256(matches[0].read_bytes()).hexdigest() != subject["sha256"]:
        raise RuntimeError("Downloaded bytes no longer match the signed receipt")
    packages[subject["file"]] = matches[0]

metadata = {}
for machine in ("x86_64", "aarch64"):
    top = f"cupidcoin-testnet-v1-linux-{machine}-{REVISION[:12]}"
    with tarfile.open(packages[top + ".tar.gz"], "r:gz") as archive:
        info = json.load(archive.extractfile(top + "/BUILD-INFO.json"))
        if (info["source_revision"], info["target"], info["source_date_epoch"]) != (
                REVISION, f"linux-{machine}", EPOCH):
            raise RuntimeError("Unexpected internal node build identity")
        for name, digest in info["sha256"].items():
            if hashlib.sha256(archive.extractfile(top + "/" + name).read()).hexdigest() != digest:
                raise RuntimeError("Node member does not match its build inventory")
        metadata[machine] = info
for arch in ("amd64", "arm64"):
    name = f"cupidcoin-testnet-wallet_0.1.0~testnet.{EPOCH}+git{REVISION[:12]}_{arch}.deb"
    fields = {}
    for field in ("Package", "Version", "Architecture"):
        fields[field] = subprocess.check_output(["dpkg-deb", "--field", packages[name], field], text=True).strip()
    if fields != {"Package": "cupidcoin-testnet-wallet", "Version": f"0.1.0~testnet.{EPOCH}+git{REVISION[:12]}",
                  "Architecture": arch}:
        raise RuntimeError("Unexpected Debian package identity")
    metadata[arch] = fields
save("package-internal-identities.json", metadata)

x86_name = f"cupidcoin-testnet-v1-linux-x86_64-{REVISION[:12]}"
qualification = verify_package(packages[x86_name + ".tar.gz"], REVISION, EPOCH, require_disk_history=True)
save("local-x86-package-qualification.json", qualification)
started = datetime.datetime.now(datetime.timezone.utc).isoformat()
with tempfile.TemporaryDirectory(prefix="cupid-final-candidate-probe-") as temporary:
    node = Path(temporary) / "cupidcoin"
    with tarfile.open(packages[x86_name + ".tar.gz"], "r:gz") as archive:
        node.write_bytes(archive.extractfile(x86_name + "/bin/cupidcoin").read())
    if hashlib.sha256(node.read_bytes()).hexdigest() != qualification["binary_sha256"]["bin/cupidcoin"]:
        raise RuntimeError("Extracted probe binary does not match qualification")
    node.chmod(0o700)
    result = subprocess.run([
        sys.executable, SOURCE / "contrib" / "check-testnet-peers.py", node,
        "45.56.117.237:39454", "3.144.252.148:39454", "--network", "testnet-v1",
        "--max-passes", "8", "--max-blocks", "4", "--max-bytes", "1048576",
        "--max-time-ms", "5000", "--min-height", "14", "--compare-ancestry",
    ], capture_output=True, text=True, check=False, timeout=180)
    (OUTPUT / "public-peer-probe.stderr").write_text(result.stderr, encoding="utf-8")
    (OUTPUT / "public-peer-probe.json").write_text(result.stdout, encoding="utf-8")
save("local-execution.json", {
    "source_revision": REVISION,
    "probe_started_at_utc": started,
    "probe_ended_at_utc": datetime.datetime.now(datetime.timezone.utc).isoformat(),
    "probe_exit_code": result.returncode,
    "binary_sha256": qualification["binary_sha256"],
    "independent_operators": False,
    "actions": ["inspect internal identities", "exercise test-profile verification and disk history recovery",
                "bounded pull-only sync and ancestry comparison against two IPv4 public seeds"],
})
if result.returncode:
    raise RuntimeError(f"Public-peer probe exited {result.returncode}: {result.stderr}")
report = json.loads(result.stdout)
print(json.dumps({"package_qualification": "passed", "peer_status": report["status"],
                  "ancestry": report.get("ancestry"),
                  "views": [{"endpoint": peer["endpoint"], "verified": peer["verified"]} for peer in report["peers"]]}, indent=2))
