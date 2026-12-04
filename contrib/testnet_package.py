"""Archive and verify a native Linux testnet node."""

import argparse
import gzip
import hashlib
import io
import json
import os
from pathlib import Path
import platform
import re
import shutil
import subprocess
import tarfile
import tempfile


SOURCE_FILES = {
    "LICENSE": "LICENSE",
    "NOTICE.md": "NOTICE.md",
    "README.md": "docs/deployment/testnet-v1-linux.md",
    "cupidcoin-testnet-v1.service": "contrib/systemd/cupidcoin-testnet-v1.service",
    "source-sbom.cdx.json": "docs/source-sbom.cdx.json",
}
ELF_MACHINES = {"x86_64": 62, "aarch64": 183}
PACKAGE_LAYOUT = 2
LEGACY_BINARIES = ("bin/cupidcoin",)
BINARIES = (*LEGACY_BINARIES, "bin/cupidcoin-history")
GENESIS = {
    "regtest": "02a5441bc37454fc121e0a1c3a0a29410a6e1cacdd499f663be8dac4838869c41d21296d34cf4820f98b1b5dad8da02f",
    "private-test": "0a4411e50b429d6adcf2a2f4408c82aacac20e91ddab04ec3844152daeb9c934adc6dcc960077745ece7657130483340",
    "testnet-v1": "000bbe49ac64ac8d2bf7ed1b6bf4738ffd51969c060c2958528e7b5c13f0cec818e4b9561c077147527fe22feb93f3cf",
}


def _native_machine():
    machine = platform.machine()
    if platform.system() != "Linux" or machine not in ELF_MACHINES:
        raise ValueError("testnet packaging supports native Linux x86-64 and ARM64 builds")
    return machine


def _package_basename(revision, machine):
    return f"cupidcoin-testnet-v1-linux-{machine}-{revision[:12]}"


def _first_line(command, env):
    return subprocess.check_output(command, text=True, env=env).splitlines()[0]


def _compiler(build, name):
    for line in (build / "CMakeCache.txt").read_text().splitlines():
        if line.startswith(f"CMAKE_{name}_COMPILER:"):
            return line.split("=", 1)[1]
    raise ValueError(f"CMake did not record the {name} compiler")


def _runtime_inputs(binary, env):
    dynamic = subprocess.check_output(["readelf", "-dW", binary], text=True, env=env)
    versions = subprocess.check_output(["readelf", "-VW", binary], text=True, env=env)
    needed = re.findall(r"\(NEEDED\).*?\[(.*?)\]", dynamic)
    if not needed:
        raise ValueError("the Linux testnet package expects a dynamically linked system runtime")
    required = {}
    for prefix in ("GLIBC", "GLIBCXX", "CXXABI", "GCC"):
        names = re.findall(rf"\b{prefix}_([0-9]+(?:\.[0-9]+)+)\b", versions)
        if names:
            required[prefix] = max(names, key=lambda version: tuple(map(int, version.split("."))))
    return {"needed": sorted(needed), "symbol_versions": required}


def _check_layout(info, layout):
    # Layout 1 was implicit. Never infer it from a missing executable in a
    # newly qualified package; the caller must explicitly request it.
    if layout not in (1, PACKAGE_LAYOUT) or (layout == 1 and "package_layout" in info) or (
            layout == PACKAGE_LAYOUT and info.get("package_layout") != PACKAGE_LAYOUT):
        raise ValueError("build inventory does not match the requested package layout")


def _check_elf(executable, machine, name):
    if (len(executable) < 64 or executable[:7] != b"\x7fELF\x02\x01\x01" or
            int.from_bytes(executable[18:20], "little") != ELF_MACHINES[machine]):
        raise ValueError(f"{name} is not a native little-endian ELF64 executable")


def _check_static_runtime(runtime, name):
    if any(library.startswith(("libcrypto.so", "libsqlite3.so")) for library in runtime["needed"]):
        raise ValueError(f"{name} does not link the pinned static libraries")


def qualify_history(node, utility, scratch, *, require_disk_history=False):
    """Round-trip disposable regtest blocks with the actual packaged programs."""
    source = scratch / "history-source"
    archive = scratch / "history.archive"
    restored = scratch / "history-restored"
    profile = "regtest"

    def core(*args, directory=source):
        return subprocess.check_output(
            [node, "--network", profile, "--datadir", directory, *map(str, args)],
            text=True, timeout=30)

    def history(*args):
        return json.loads(subprocess.check_output(
            [utility, *map(str, args)], text=True, timeout=30))

    owner = core("owner-address", "ab" * 48).strip()
    mined = json.loads(core("mine", 3, owner))
    exported = history("export", profile, source, archive)
    if (exported["genesis"], exported["tip"], exported["block_records"], exported["source_bound"]) != (
            GENESIS[profile], mined["tip"], 3, True):
        raise ValueError("packaged history export did not identify the disposable chain")
    commitment = exported["commitment"]
    if not re.fullmatch(r"[0-9a-f]{96}", commitment) or commitment == "0" * 96:
        raise ValueError("invalid packaged history commitment")
    unbound = history("verify", profile, archive)
    if unbound != dict(exported, source_bound=False):
        raise ValueError("packaged history verification without commitment differs from export")
    if history("verify", profile, archive, commitment) != exported:
        raise ValueError("packaged history verification differs from committed export")
    disk_result = {}
    if require_disk_history:
        workspace = scratch / "history-scratch"
        workspace.mkdir(mode=0o700)

        def require_empty_workspace():
            if not workspace.is_dir() or any(workspace.iterdir()):
                raise ValueError("packaged disk history verification left scratch data")

        if history("verify-disk", profile, archive, workspace) != unbound:
            raise ValueError("packaged disk verification differs from unbound resident verification")
        require_empty_workspace()
        if history("verify-disk", profile, archive, workspace, commitment) != exported:
            raise ValueError("packaged disk verification differs from committed export")
        require_empty_workspace()
        rejected = subprocess.run(
            [utility, "verify-disk", profile, archive, workspace, "0" * 96],
            capture_output=True, text=True, timeout=30)
        if rejected.returncode == 0 or rejected.stdout:
            raise ValueError("packaged disk verification accepted an incorrect commitment")
        require_empty_workspace()

        # Compute the expected checksum from the independently opened source
        # node. Use the archive locator only for its offset.
        original = scratch / "history-original.block"
        core("export-block", mined["tip"], original)
        body = original.read_bytes()
        tag = b"CupidCoin/chainstate-block/v1"
        body_hash = hashlib.sha3_384(len(tag).to_bytes(4, "little") + tag + body).hexdigest()
        location = history("locate", profile, archive, commitment, mined["tip"])
        if (location["id"], location["body_hash"], location["commitment"]) != (
                mined["tip"], body_hash, commitment):
            raise ValueError("packaged archive location disagrees with the source block")
        if history("locate-disk", profile, archive, workspace, commitment, mined["tip"]) != location:
            raise ValueError("packaged disk and resident history locators disagree")
        require_empty_workspace()
        recovered = scratch / "history-recovered.block"
        rejected = subprocess.run(
            [utility, "recover-body", profile, archive, str(location["offset"]), mined["tip"], "0" * 96, recovered],
            capture_output=True, text=True, timeout=30)
        if rejected.returncode == 0 or rejected.stdout or recovered.exists():
            raise ValueError("packaged body recovery accepted an incorrect checksum")
        recovery = history("recover-body", profile, archive, location["offset"], mined["tip"], body_hash, recovered)
        if (recovery != {"id": mined["tip"], "body_hash": body_hash, "body_bytes": len(body)} or
                recovered.read_bytes() != body):
            raise ValueError("packaged body recovery differs from the source block")
        disk_result = {"disk_verified_without_commitment": True, "disk_verified_with_commitment": True,
                       "disk_rejected_wrong_commitment": True, "disk_scratch_clean": True,
                       "disk_location_matches": True, "rejected_wrong_body_checksum": True,
                       "recovered_source_body": True, "recovered_body_checksum": body_hash}
    rejected = subprocess.run(
        [utility, "restore", profile, archive, restored, "0" * 96],
        capture_output=True, text=True, timeout=30)
    if rejected.returncode == 0 or rejected.stdout or restored.exists():
        raise ValueError("packaged history restore accepted an incorrect commitment")
    if history("restore", profile, archive, restored, commitment) != exported:
        raise ValueError("packaged history restore differs from verified export")
    checked = json.loads(core("verify", directory=restored))
    if (checked["network"], checked["height"], checked["tip"], checked["stored_blocks"]) != (
            profile, 3, exported["tip"], 3):
        raise ValueError("packaged node cannot fully verify restored history")
    return {"profile": profile, "genesis": exported["genesis"], "tip": exported["tip"],
            "block_records": exported["block_records"], "commitment": commitment,
            "archive_sha256": hashlib.sha256(archive.read_bytes()).hexdigest(),
            "verified_without_commitment": True, "verified_with_commitment": True,
            "rejected_wrong_commitment": True, "restored_and_node_verified": True, **disk_result}


def _openssl_license(tree):
    archives = list((tree / ".deps").glob("openssl-*.tar.gz"))
    if len(archives) != 1:
        raise ValueError("expected one checked OpenSSL source archive")
    with tarfile.open(archives[0], "r:gz") as archive:
        licenses = [member for member in archive if member.isfile() and
                    member.name.split("/", 1)[-1] == "LICENSE.txt"]
        if len(licenses) != 1:
            raise ValueError("OpenSSL archive must contain one root LICENSE.txt")
        with archive.extractfile(licenses[0]) as source:
            return source.read()


def make_package(tree, build, revision, epoch, dependency_hashes, env):
    machine = _native_machine()
    contents = {name: (tree / source).read_bytes() for name, source in SOURCE_FILES.items()}
    contents.update({name: (build / Path(name).name).read_bytes() for name in BINARIES})
    contents["licenses/OpenSSL-LICENSE.txt"] = _openssl_license(tree)
    # The C++ compiler is the one CMake selected. The dependency builders use CC.
    cxx = _compiler(build, "CXX")
    metadata = {
        "package_layout": PACKAGE_LAYOUT,
        "profile": "testnet-v1",
        "source_revision": revision,
        "source_date_epoch": epoch,
        "target": f"linux-{machine}",
        "toolchain": {
            "cc": _first_line([env.get("CC", "cc"), "--version"], env),
            "cxx": _first_line([cxx, "--version"], env),
            "cmake": _first_line(["cmake", "--version"], env),
            "libc": _first_line(["getconf", "GNU_LIBC_VERSION"], env),
        },
        "elf_runtime": {name: _runtime_inputs(build / Path(name).name, env) for name in BINARIES},
        "linked_static_libraries": dependency_hashes,
        "sha256": {name: hashlib.sha256(data).hexdigest() for name, data in contents.items()},
    }
    contents["BUILD-INFO.json"] = (json.dumps(metadata, sort_keys=True, indent=2) + "\n").encode()
    basename = _package_basename(revision, machine)
    path = build / (basename + ".tar.gz")
    with path.open("wb") as stream:
        with gzip.GzipFile(fileobj=stream, mode="wb", filename="", mtime=epoch, compresslevel=9) as compressed:
            with tarfile.open(fileobj=compressed, mode="w", format=tarfile.USTAR_FORMAT) as archive:
                for name, data in sorted(contents.items()):
                    member = tarfile.TarInfo(f"{basename}/{name}")
                    member.mode = 0o755 if name in BINARIES else 0o644
                    member.mtime = epoch
                    member.size = len(data)
                    archive.addfile(member, io.BytesIO(data))
    return path


def publish_package(archive, directory):
    directory.mkdir(parents=True, exist_ok=True)
    destination = directory / archive.name
    with tempfile.NamedTemporaryFile(dir=directory, prefix=".cupidcoin-package-") as temporary:
        with archive.open("rb") as source:
            shutil.copyfileobj(source, temporary)
        temporary.flush()
        os.fsync(temporary.fileno())
        try:
            os.link(temporary.name, destination, follow_symlinks=False)
        except FileExistsError:
            if destination.is_symlink() or not destination.is_file():
                raise ValueError(f"package destination is not a regular file: {destination}")
            subprocess.run(["cmp", archive, destination], check=True)
    return destination


def verify_package(path, revision, epoch, *, layout=PACKAGE_LAYOUT, require_disk_history=False):
    if require_disk_history and layout != PACKAGE_LAYOUT:
        raise ValueError("disk history qualification requires a package containing the history utility")
    machine = _native_machine()
    top = _package_basename(revision, machine)
    if path.name != top + ".tar.gz":
        raise ValueError("archive name does not match the native architecture and source revision")
    binaries = LEGACY_BINARIES if layout == 1 else BINARIES
    payloads = {*SOURCE_FILES, *binaries, "licenses/OpenSSL-LICENSE.txt"}
    expected = sorted(f"{top}/{name}" for name in payloads | {"BUILD-INFO.json"})

    with tarfile.open(path, "r:gz") as archive:
        members = archive.getmembers()
        if [member.name for member in members] != expected or any(not member.isfile() for member in members):
            raise ValueError("package member list does not match the release layout")
        metadata = json.load(archive.extractfile(f"{top}/BUILD-INFO.json"))
        _check_layout(metadata, layout)
        if (metadata["profile"], metadata["target"], metadata["source_revision"], metadata["source_date_epoch"]) != (
                "testnet-v1", f"linux-{machine}", revision, epoch):
            raise ValueError("package metadata differs from the requested profile, host or revision")
        observed = {}
        for member in members:
            name = member.name.split("/", 1)[1]
            mode = 0o755 if name in binaries else 0o644
            if (member.mode, member.uid, member.gid, member.mtime) != (mode, 0, 0, epoch):
                raise ValueError(f"invalid archive metadata for {name}")
            if name in payloads:
                with archive.extractfile(member) as stream:
                    observed[name] = hashlib.sha256(stream.read()).hexdigest()
        if observed != metadata["sha256"]:
            raise ValueError("package member digests differ from the build inventory")
        executables = {name: archive.extractfile(f"{top}/{name}").read() for name in binaries}

    expected_runtime = ({"bin/cupidcoin": metadata["elf_runtime"]} if layout == 1 else metadata["elf_runtime"])
    if expected_runtime.keys() != set(binaries):
        raise ValueError("package ELF inventory does not match the requested binary set")
    runtime = {}
    qualification = {"source_revision": revision, "target": metadata["target"], "package_layout": layout,
                     "binary_sha256": {name: observed[name] for name in binaries},
                     "verified_genesis": GENESIS}
    with tempfile.TemporaryDirectory(prefix="cupid-package-check-") as temporary:
        root = Path(temporary)
        for name, executable in executables.items():
            _check_elf(executable, machine, name)
            binary = root / Path(name).name
            binary.write_bytes(executable)
            binary.chmod(0o700)
            runtime[name] = _runtime_inputs(binary, dict(os.environ, LC_ALL="C"))
            if runtime[name] != expected_runtime[name]:
                raise ValueError(f"ELF runtime differs from the build inventory: {name}")
            if layout == PACKAGE_LAYOUT:
                _check_static_runtime(runtime[name], name)
        for profile, genesis in GENESIS.items():
            state = json.loads(subprocess.check_output(
                [root / "cupidcoin", "--network", profile, "--datadir", root / profile, "verify"],
                text=True, timeout=20))
            if (state["network"], state["height"], state["tip"]) != (profile, 0, genesis):
                raise ValueError(f"unexpected genesis from the packaged {profile} node")
        if layout == PACKAGE_LAYOUT:
            qualification["history_archive"] = qualify_history(root / "cupidcoin", root / "cupidcoin-history", root,
                                                               require_disk_history=require_disk_history)
    qualification["elf_runtime"] = runtime
    return qualification


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description="Verify and execute a trusted, freshly built testnet archive.")
    parser.add_argument("archive", type=Path)
    parser.add_argument("--revision", required=True)
    parser.add_argument("--source-date-epoch", required=True, type=int)
    parser.add_argument("--layout", type=int, choices=(1, PACKAGE_LAYOUT), default=PACKAGE_LAYOUT,
                        help="explicitly select layout 1 for older node-only releases (default: 2)")
    parser.add_argument("--require-disk-history", action="store_true",
                        help="also require disk archive verification, location and body recovery")
    options = parser.parse_args()
    print(json.dumps(verify_package(options.archive, options.revision, options.source_date_epoch,
                                    layout=options.layout, require_disk_history=options.require_disk_history),
                     sort_keys=True))
