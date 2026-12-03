"""Archive a verified Linux testnet build with deterministic member metadata."""

import gzip
import hashlib
import io
import json
import os
import platform
import re
import shutil
import subprocess
import tarfile
import tempfile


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
    machine = platform.machine()
    if platform.system() != "Linux" or machine not in ("x86_64", "aarch64"):
        raise ValueError("testnet packaging supports native Linux x86-64 and ARM64 builds")
    binary = build / "cupidcoin"
    contents = {
        "bin/cupidcoin": binary.read_bytes(),
        "LICENSE": (tree / "LICENSE").read_bytes(),
        "NOTICE.md": (tree / "NOTICE.md").read_bytes(),
        "README.md": (tree / "docs/deployment/testnet-v1-linux.md").read_bytes(),
        "cupidcoin-testnet-v1.service": (tree / "contrib/systemd/cupidcoin-testnet-v1.service").read_bytes(),
        "source-sbom.cdx.json": (tree / "docs/source-sbom.cdx.json").read_bytes(),
        "licenses/OpenSSL-LICENSE.txt": _openssl_license(tree),
    }
    # The C++ compiler is the one CMake selected. The dependency builders use CC.
    cxx = _compiler(build, "CXX")
    metadata = {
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
        "elf_runtime": _runtime_inputs(binary, env),
        "linked_static_libraries": dependency_hashes,
        "sha256": {name: hashlib.sha256(data).hexdigest() for name, data in contents.items()},
    }
    contents["BUILD-INFO.json"] = (json.dumps(metadata, sort_keys=True, indent=2) + "\n").encode()
    basename = f"cupidcoin-testnet-v1-linux-{machine}-{revision[:12]}"
    path = build / (basename + ".tar.gz")
    with path.open("wb") as stream:
        with gzip.GzipFile(fileobj=stream, mode="wb", filename="", mtime=epoch, compresslevel=9) as compressed:
            with tarfile.open(fileobj=compressed, mode="w", format=tarfile.USTAR_FORMAT) as archive:
                for name, data in sorted(contents.items()):
                    member = tarfile.TarInfo(f"{basename}/{name}")
                    member.mode = 0o755 if name == "bin/cupidcoin" else 0o644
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
