"""Compare Linux node executables built from one Git revision at two paths."""
import argparse
import hashlib
import os
from pathlib import Path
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
    parser.add_argument("--openssl-prefix", type=Path, default=repo / ".deps/openssl")
    parser.add_argument("--sqlite-prefix", type=Path, default=repo / ".deps/sqlite")
    args = parser.parse_args()
    openssl = args.openssl_prefix.resolve()
    sqlite = args.sqlite_prefix.resolve()
    crypto_lib = openssl / "lib/libcrypto.a"
    sqlite_lib = sqlite / "lib/libsqlite3.a"
    for path in (crypto_lib, sqlite_lib, openssl / "include/openssl/crypto.h", sqlite / "include/sqlite3.h"):
        if not path.is_file():
            parser.error(f"required build input is missing: {path}")
    git = ["git", "-C", str(repo)]
    revision = subprocess.check_output([*git, "rev-parse", "HEAD"], text=True).strip()
    epoch = subprocess.check_output([*git, "show", "-s", "--format=%ct", revision], text=True).strip()
    env = dict(os.environ, SOURCE_DATE_EPOCH=epoch, LC_ALL="C", TZ="UTC")
    print(f"Revision {revision}, SOURCE_DATE_EPOCH={epoch}", flush=True)
    for archive in (crypto_lib, sqlite_lib):
        print(f"{digest(archive)}  {archive.name}", flush=True)

    with tempfile.TemporaryDirectory(prefix="cupid-node-rebuild-") as temporary:
        root = Path(temporary)
        source = root / "source.tar"
        subprocess.run([*git, "archive", "-o", source, revision], check=True)
        binaries = []
        for name in ("first", "second-longer-directory"):
            tree = root / name
            tree.mkdir()
            subprocess.run(["tar", "-xf", source, "-C", tree], check=True)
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
            print(f"{digest(node)}  {name}/cupidcoin", flush=True)
            binaries.append(node)
        subprocess.run(["cmp", *binaries], check=True)
        print("Both Linux executables are byte-identical.")


if __name__ == "__main__":
    main()
