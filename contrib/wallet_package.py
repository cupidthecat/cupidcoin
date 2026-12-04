"""Build and qualify CupidCoin's Ubuntu desktop preview package."""

import argparse
from configparser import ConfigParser
import hashlib
import io
import json
import os
from pathlib import Path, PurePosixPath
import shlex
import subprocess
import tarfile
import tempfile
import time

from testnet_package import (GENESIS, PACKAGE_LAYOUT, _check_elf, _check_layout, _check_static_runtime,
                             _compiler, _first_line, _native_machine, _openssl_license, _runtime_inputs,
                             qualify_history)


PACKAGE = "cupidcoin-testnet-wallet"
DOC = f"usr/share/doc/{PACKAGE}"
DESKTOP = f"usr/share/applications/{PACKAGE}.desktop"
LEGACY_BINARIES = ("usr/bin/cupidcoin", "usr/bin/cupidcoin-qt")
BINARIES = (*LEGACY_BINARIES, "usr/bin/cupidcoin-history")
BUILD_INFO = f"{DOC}/BUILD-INFO.json"
SOURCES = {
    DESKTOP: "contrib/cupidcoin-testnet-wallet.desktop",
    f"{DOC}/copyright": "LICENSE",
    f"{DOC}/NOTICE.md": "NOTICE.md",
    f"{DOC}/README.md": "docs/deployment/testnet-wallet-ubuntu.md",
    f"{DOC}/source-sbom.cdx.json": "docs/source-sbom.cdx.json",
}
LICENSES = {
    f"{DOC}/GPL-3": "/usr/share/common-licenses/GPL-3",
    f"{DOC}/LGPL-3": "/usr/share/common-licenses/LGPL-3",
    f"{DOC}/Qt-COPYRIGHT": "/usr/share/doc/libqt6core6t64/copyright",
}
OPENSSL_LICENSE = f"{DOC}/OpenSSL-LICENSE.txt"
QT_NOTICE = f"{DOC}/Qt-NOTICE.txt"
COMMON_MEMBERS = {*SOURCES, *LICENSES, OPENSSL_LICENSE, QT_NOTICE, BUILD_INFO}


def _architecture():
    machine = _native_machine()
    architecture = {"x86_64": "amd64", "aarch64": "arm64"}[machine]
    if _first_line(["dpkg", "--print-architecture"], dict(os.environ, LC_ALL="C")) != architecture:
        raise ValueError("dpkg architecture differs from the native CPU")
    return architecture


def _version(revision, epoch):
    return f"0.1.0~testnet.{epoch}+git{revision[:12]}"


def _filename(revision, epoch, architecture):
    return f"{PACKAGE}_{_version(revision, epoch)}_{architecture}.deb"


def _sha256(data):
    return hashlib.sha256(data).hexdigest()


def _runtime_dependencies(build, env):
    with tempfile.TemporaryDirectory(dir=build, prefix="deb-deps-") as temporary:
        root = Path(temporary)
        pkg_dir = Path("debian") / PACKAGE
        (root / pkg_dir / "usr/bin").mkdir(parents=True)
        (root / pkg_dir / "DEBIAN").mkdir()
        (root / "debian/control").write_text(
            f"Source: {PACKAGE}\n\nPackage: {PACKAGE}\nArchitecture: any\n", encoding="utf-8")
        for name in BINARIES:
            os.link(build / Path(name).name, root / pkg_dir / name)
        prefix = "shlibs:Depends="
        depends = subprocess.check_output(
            ["dpkg-shlibdeps", "-O", *[pkg_dir / name for name in BINARIES]],
            cwd=root, env=env, text=True).strip()
        if not depends.startswith(prefix) or "\n" in depends or not depends[len(prefix):]:
            raise ValueError("dpkg-shlibdeps did not report runtime dependencies")
        return depends[len(prefix):] + ", qt6-qpa-plugins"


def _qt_source(env):
    return _first_line(["dpkg-query", "-W", "-f=${source:Package} ${source:Version}\n", "libqt6core6t64"], env)


def make_wallet_package(tree, build, revision, epoch, dependency_hashes, env):
    arch = _architecture()
    version = _version(revision, epoch)
    depends = _runtime_dependencies(build, env)
    qt_source = _qt_source(env)
    files = {name: (tree / source).read_bytes() for name, source in SOURCES.items()}
    files.update({path: Path(source).read_bytes() for path, source in LICENSES.items()})
    files.update({name: (build / Path(name).name).read_bytes() for name in BINARIES})
    files[OPENSSL_LICENSE] = _openssl_license(tree)
    files[QT_NOTICE] = (
        "CupidCoin Wallet dynamically links to the Ubuntu Qt 6 libraries. Ubuntu supplies the libraries and "
        "platform plugins through package dependencies. See LGPL-3 and Qt-COPYRIGHT in this directory.\n"
        f"The build used Ubuntu source package {qt_source}. Get that source and packaging patches from "
        "https://launchpad.net/ubuntu/+source/qt6-base or with apt source on a system with Ubuntu source repositories.\n"
        "The standard dynamic loader allows replacing the Qt shared libraries. Build instructions for CupidCoin "
        f"are at https://github.com/cupidthecat/cupidcoin/blob/{revision}/docs/qt-wallet.md.\n"
    ).encode()
    metadata = {
        "package_layout": PACKAGE_LAYOUT,
        "profile": "testnet-v1",
        "source_revision": revision,
        "source_date_epoch": epoch,
        "architecture": arch,
        "depends": depends,
        "qt_source": qt_source,
        "toolchain": {
            "cc": _first_line([env.get("CC", "cc"), "--version"], env),
            "cxx": _first_line([_compiler(build, "CXX"), "--version"], env),
            "cmake": _first_line(["cmake", "--version"], env),
            "libc": _first_line(["getconf", "GNU_LIBC_VERSION"], env),
            "dpkg": _first_line(["dpkg-deb", "--version"], env),
        },
        "elf_runtime": {name: _runtime_inputs(build / Path(name).name, env) for name in BINARIES},
        "linked_static_libraries": dependency_hashes,
        "sha256": {name: _sha256(data) for name, data in files.items()},
    }
    files[BUILD_INFO] = (json.dumps(metadata, sort_keys=True, indent=2) + "\n").encode()
    with tempfile.TemporaryDirectory(dir=build, prefix="deb-stage-") as temporary:
        stage = Path(temporary)
        for name, data in sorted(files.items()):
            path = stage / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(data)
            path.chmod(0o755 if name in BINARIES else 0o644)
        control = stage / "DEBIAN/control"
        control.parent.mkdir()
        size = sum((len(data) + 1023) // 1024 for data in files.values())
        control.write_text(
            f"Package: {PACKAGE}\nVersion: {version}\nArchitecture: {arch}\n"
            "Maintainer: CupidCoin contributors <cupidthecat@users.noreply.github.com>\n"
            "Section: utils\nPriority: optional\n"
            f"Depends: {depends}\nRecommends: qt6-wayland\nInstalled-Size: {size}\n"
            "Homepage: https://github.com/cupidthecat/cupidcoin\n"
            "Description: CupidCoin testnet desktop wallet and node\n"
            " Includes the Qt wallet, matching command-line node and offline history archive utility\n"
            " for valueless test networks.\n",
            encoding="utf-8",
        )
        control.chmod(0o644)
        for path in [*stage.rglob("*"), stage]:
            if path.is_dir():
                path.chmod(0o755)
            os.utime(path, (epoch, epoch))
        archive = build / _filename(revision, epoch, arch)
        subprocess.run(["dpkg-deb", "--root-owner-group", "--build", stage, archive], env=env, check=True)
    return archive


def _deb_tar(path, operation):
    data = subprocess.check_output(["dpkg-deb", operation, path])
    return tarfile.open(fileobj=io.BytesIO(data), mode="r:")


def verify_package(path, revision, epoch, *, layout=PACKAGE_LAYOUT):
    arch = _architecture()
    binaries = LEGACY_BINARIES if layout == 1 else BINARIES
    members = COMMON_MEMBERS | set(binaries)
    if path.name != _filename(revision, epoch, arch):
        raise ValueError("unexpected desktop package filename")
    with _deb_tar(path, "--ctrl-tarfile") as archive:
        control_files = [member for member in archive if not member.isdir()]
        if len(control_files) != 1 or not control_files[0].isfile() or control_files[0].name != "./control":
            raise ValueError("unexpected package control files")
    with _deb_tar(path, "--fsys-tarfile") as archive:
        files = {}
        expected_dirs = {parent.as_posix() for name in members for parent in PurePosixPath(name).parents}
        for member in archive:
            name = member.name.removeprefix("./")
            if (member.uid, member.gid, member.mtime) != (0, 0, epoch):
                raise ValueError(f"invalid package metadata for {name}")
            if member.isdir() and name in expected_dirs and member.mode == 0o755:
                continue
            mode = 0o755 if name in binaries else 0o644
            if not member.isfile() or name not in members or name in files or member.mode != mode:
                raise ValueError(f"unexpected package entry {name}")
            files[name] = archive.extractfile(member).read()
    if files.keys() != members:
        raise ValueError("package is missing a release file")
    info = json.loads(files.pop(BUILD_INFO))
    _check_layout(info, layout)
    if (info["profile"], info["architecture"], info["source_revision"], info["source_date_epoch"]) != (
            "testnet-v1", arch, revision, epoch):
        raise ValueError("build inventory differs from the requested profile, host or revision")
    if info["sha256"] != {name: _sha256(content) for name, content in files.items()}:
        raise ValueError("package entries differ from the build inventory")
    for field, expected in (("Package", PACKAGE), ("Version", _version(revision, epoch)),
                            ("Architecture", arch), ("Depends", info["depends"])):
        actual = subprocess.check_output(["dpkg-deb", "-f", path, field], text=True).strip()
        if actual != expected:
            raise ValueError(f"package control field {field} differs")
    if info["elf_runtime"].keys() != set(binaries):
        raise ValueError("package ELF inventory does not match the requested binary set")
    machine = _native_machine()
    env = dict(os.environ, LC_ALL="C")
    with tempfile.TemporaryDirectory(prefix="cupidcoin-deb-check-") as temporary:
        root = Path(temporary)
        for name in binaries:
            elf = files[name]
            _check_elf(elf, machine, name)
            binary = root / Path(name).name
            binary.write_bytes(elf)
            runtime = _runtime_inputs(binary, env)
            if runtime != info["elf_runtime"][name]:
                raise ValueError(f"package ELF runtime differs from the build inventory: {name}")
            _check_static_runtime(runtime, name)
    if not {"libQt6Core.so.6", "libQt6Gui.so.6", "libQt6Widgets.so.6"}.issubset(
            info["elf_runtime"][BINARIES[1]]["needed"]):
        raise ValueError("the wallet is missing its Qt shared-library dependencies")
    return info


def _wait_for(process, ready, failure):
    for _ in range(100):
        if process.poll() is not None:
            break
        if ready():
            return
        time.sleep(0.1)
    raise RuntimeError(failure)


def _stop(process):
    if process.poll() is None:
        process.terminate()
        try:
            process.wait(timeout=5)
        except subprocess.TimeoutExpired:
            process.kill()
            process.wait()


def verify_installed(root, info, *, layout=PACKAGE_LAYOUT, require_disk_history=False):
    if require_disk_history and layout != PACKAGE_LAYOUT:
        raise ValueError("disk history qualification requires an installed history utility")
    _check_layout(info, layout)
    binaries = LEGACY_BINARIES if layout == 1 else BINARIES
    env = dict(os.environ, LC_ALL="C.UTF-8", QT_QPA_PLATFORM="xcb")
    for name, digest in info["sha256"].items():
        if _sha256((root / name).read_bytes()) != digest:
            raise ValueError(f"installed file differs from the package: {name}")
    for name in binaries:
        if _runtime_inputs(root / name, env) != info["elf_runtime"][name]:
            raise ValueError(f"installed ELF runtime differs from the build inventory: {name}")
    desktop = ConfigParser(interpolation=None)
    desktop.read(root / DESKTOP, encoding="utf-8")
    entry = desktop["Desktop Entry"]
    exec_line = shlex.split(entry["Exec"])
    if exec_line != ["/usr/bin/cupidcoin-qt", "--network", "testnet-v1"]:
        raise ValueError("the desktop launcher must open the testnet-v1 wallet")
    launcher = [root / exec_line[0].lstrip("/"), *exec_line[1:]]
    with tempfile.TemporaryDirectory(prefix="cupidcoin-installed-wallet-") as temporary:
        scratch = Path(temporary)
        for profile, genesis in GENESIS.items():
            state = json.loads(subprocess.check_output(
                [root / BINARIES[0], "--network", profile, "--datadir", scratch / profile, "verify"],
                text=True, timeout=20))
            if (state["network"], state["height"], state["tip"]) != (profile, 0, genesis):
                raise ValueError(f"unexpected installed {profile} genesis")
        history = (qualify_history(root / BINARIES[0], root / BINARIES[2], scratch,
                                   require_disk_history=require_disk_history)
                   if layout == PACKAGE_LAYOUT else None)
        node_dir = scratch / "rpc-node"
        node = [root / BINARIES[0], "--network", "testnet-v1", "--datadir", node_dir]
        with (scratch / "node.log").open("w+") as log:
            server = subprocess.Popen([*node, "rpc-serve"], stdout=log, stderr=log)
            try:
                _wait_for(server, (node_dir / "local-rpc.sock").is_socket, "installed node RPC did not start")
                observation = json.loads(subprocess.check_output(
                    [*node, "rpc-transaction-status", "ab" * 48], text=True, timeout=10))
                if observation["tip"] != GENESIS["testnet-v1"] or observation["status"] != "unknown":
                    raise ValueError("installed node returned an unexpected transaction status")
            finally:
                _stop(server)
        title = "CupidCoin Wallet — testnet-v1"
        with (scratch / "wallet.log").open("w+") as log:
            wallet = subprocess.Popen(launcher, env=env, stdout=log, stderr=log)
            try:
                def window_is_mapped():
                    result = subprocess.run(["xwininfo", "-name", title], env=env,
                                            capture_output=True, text=True, timeout=5)
                    return result.returncode == 0 and "Map State: IsViewable" in result.stdout

                _wait_for(wallet, window_is_mapped, "installed desktop launcher did not map its testnet window")
            except RuntimeError as error:
                log.seek(0)
                raise RuntimeError(f"{error}\n{log.read()}") from error
            finally:
                _stop(wallet)
    result = {"desktop_window": title, "verified_genesis": GENESIS, "rpc_status": observation["status"],
              "installed_qt_source": _qt_source(env)}
    if history is not None:
        result["history_archive"] = history
    return result


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description="Verify a trusted, freshly built desktop package.")
    parser.add_argument("package", type=Path)
    parser.add_argument("--revision", required=True)
    parser.add_argument("--source-date-epoch", type=int, required=True)
    parser.add_argument("--layout", type=int, choices=(1, PACKAGE_LAYOUT), default=PACKAGE_LAYOUT,
                        help="explicitly select layout 1 for older two-binary releases (default: 2)")
    parser.add_argument("--installed-root", type=Path, help="also qualify an installed package under Xvfb")
    parser.add_argument("--require-disk-history", action="store_true",
                        help="also require disk archive verification, location and body recovery during installation qualification")
    args = parser.parse_args()
    if args.require_disk_history and (args.installed_root is None or args.layout != PACKAGE_LAYOUT):
        parser.error("--require-disk-history requires --installed-root and layout 2")
    info = verify_package(args.package, args.revision, args.source_date_epoch, layout=args.layout)
    binaries = LEGACY_BINARIES if args.layout == 1 else BINARIES
    result = {"source_revision": info["source_revision"], "architecture": info["architecture"],
              "package_layout": args.layout, "elf_runtime": info["elf_runtime"],
              "binary_sha256": {name: info["sha256"][name] for name in binaries}}
    if args.installed_root:
        result.update(verify_installed(args.installed_root, info, layout=args.layout,
                                       require_disk_history=args.require_disk_history))
    print(json.dumps(result, sort_keys=True))
