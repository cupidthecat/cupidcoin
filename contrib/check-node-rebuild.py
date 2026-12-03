"""Compare Linux node executables built from one Git revision at two paths."""
import argparse
import hashlib
import os
from pathlib import Path
import shutil
import subprocess
import tempfile


def digest(path):
    sha = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            sha.update(chunk)
    return sha.hexdigest()


def main():
    repo = Path(__file__).resolve().parent.parent
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--openssl-prefix", type=Path)
    parser.add_argument("--sqlite-prefix", type=Path)
    parser.add_argument("--rebuild-dependencies", action="store_true",
                        help="compile the pinned OpenSSL and SQLite archives at both paths")
    args = parser.parse_args()
    if args.rebuild_dependencies and (args.openssl_prefix or args.sqlite_prefix):
        parser.error("prebuilt library prefixes cannot be used with --rebuild-dependencies")
    openssl = (args.openssl_prefix or repo / ".deps/openssl").resolve()
    sqlite = (args.sqlite_prefix or repo / ".deps/sqlite").resolve()
    git = ["git", "-C", str(repo)]
    revision = subprocess.check_output([*git, "rev-parse", "HEAD"], text=True).strip()
    epoch = subprocess.check_output([*git, "show", "-s", "--format=%ct", revision], text=True).strip()
    env = dict(os.environ, SOURCE_DATE_EPOCH=epoch, LC_ALL="C", TZ="UTC")
    print(f"Revision {revision}, SOURCE_DATE_EPOCH={epoch}", flush=True)

    with tempfile.TemporaryDirectory(prefix="cupid-node-rebuild-") as temporary:
        root = Path(temporary)
        source = root / "source.tar"
        subprocess.run([*git, "archive", "-o", source, revision], check=True)
        artifacts = []
        dependency_sources = []
        for name in ("first", "second-longer-directory"):
            tree = root / name
            tree.mkdir()
            subprocess.run(["tar", "-xf", source, "-C", tree], check=True)
            if args.rebuild_dependencies:
                deps = tree / ".deps"
                deps.mkdir()
                for archive in dependency_sources:
                    shutil.copyfile(archive, deps / archive.name)
                subprocess.run(["sh", tree / "contrib/build-openssl.sh", "--staged"], env=env, check=True)
                subprocess.run(["sh", tree / "contrib/build-sqlite.sh"], env=env, check=True)
                # Share the checked source downloads. Each tree compiles its own libraries.
                dependency_sources = sorted(deps.glob("*.tar.gz"))
                openssl = deps / "openssl-stage/usr/lib/cupidcoin/openssl"
                sqlite = deps / "sqlite"
            crypto_lib = openssl / "lib/libcrypto.a"
            sqlite_lib = sqlite / "lib/libsqlite3.a"
            for path in (crypto_lib, sqlite_lib, openssl / "include/openssl/crypto.h", sqlite / "include/sqlite3.h"):
                if not path.is_file():
                    parser.error(f"required build input is missing: {path}")
            if not args.rebuild_dependencies and not artifacts:
                for path in (crypto_lib, sqlite_lib):
                    print(f"{digest(path)}  {path.name}", flush=True)
            build = tree / "build"
            subprocess.run([
                "cmake", "-S", tree, "-B", build, "-DCMAKE_BUILD_TYPE=Release", "-DBUILD_TESTING=OFF",
                "-DOPENSSL_USE_STATIC_LIBS=TRUE", f"-DOPENSSL_ROOT_DIR={openssl}",
                f"-DOPENSSL_INCLUDE_DIR={openssl / 'include'}", f"-DOPENSSL_CRYPTO_LIBRARY={crypto_lib}",
                f"-DSQLite3_INCLUDE_DIR={sqlite / 'include'}", f"-DSQLite3_LIBRARY={sqlite_lib}",
            ], env=env, check=True)
            subprocess.run(["cmake", "--build", build, "--target", "cupidcoin", "--parallel", "4"],
                           env=env, check=True)
            node = build / "cupidcoin"
            outputs = (crypto_lib, sqlite_lib, node) if args.rebuild_dependencies else (node,)
            for path in outputs:
                print(f"{digest(path)}  {name}/{path.name}", flush=True)
            artifacts.append(outputs)
        for first, second in zip(*artifacts):
            subprocess.run(["cmp", first, second], check=True)
            print(f"Both Linux builds produced byte-identical {first.name}.")


if __name__ == "__main__":
    main()
