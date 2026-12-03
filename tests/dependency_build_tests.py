"""Check dependency source isolation and failure cleanup using synthetic archives."""
import argparse
import hashlib
import io
import os
from pathlib import Path
import re
import shlex
import subprocess
import sys
import tarfile
import tempfile


checks = 0


def check(condition, reason):
    global checks
    if not condition:
        raise AssertionError(reason)
    checks += 1


def stub(path, program):
    # A shell launcher also handles Python installations whose path has spaces.
    path.write_text(
        "#!/bin/sh\nexec " + shlex.quote(sys.executable)
        + " - \"$@\" <<'CUPID_DEPENDENCY_STUB'\n"
        + program + "\nCUPID_DEPENDENCY_STUB\n"
    )
    path.chmod(0o755)


def exercise(source_root, kind):
    original = (source_root / "contrib" / f"build-{kind}.sh").read_text()
    archive_setting = re.search(r'^archive="\$dependency_dir/([^"\n]+)"$', original, re.MULTILINE)
    if not archive_setting:
        raise AssertionError(f"{kind}: cannot identify pinned archive filename")
    archive_name = archive_setting.group(1)
    if Path(archive_name).name != archive_name or not archive_name.endswith(".tar.gz"):
        raise AssertionError(f"{kind}: fixture expects one tar.gz archive filename")
    source_name = archive_name[:-7]
    if kind == "openssl":
        files = {"Configure": b"VERIFIED_OPENSSL_SOURCE\n"}
        hash_name = "sha256"
    else:
        files = {
            "sqlite3.c": b"VERIFIED_SQLITE_SOURCE\n",
            "sqlite3.h": b"VERIFIED_SQLITE_HEADER\n",
            "sqlite3ext.h": b"VERIFIED_SQLITE_EXTENSION_HEADER\n",
        }
        hash_name = "sha3_256"

    with tempfile.TemporaryDirectory(prefix=f"cupid-dependency-{kind}-") as temporary:
        project = Path(temporary)
        deps = project / ".deps"
        scripts = project / "contrib"
        stubs = project / "stubs"
        for directory in (deps, scripts, stubs):
            directory.mkdir()
        archive = deps / archive_name
        with tarfile.open(archive, "w:gz") as packed:
            for filename, data in files.items():
                entry = tarfile.TarInfo(f"{source_name}/{filename}")
                entry.size = len(data)
                packed.addfile(entry, io.BytesIO(data))
        pristine_archive = archive.read_bytes()
        digest = hashlib.new(hash_name, pristine_archive).hexdigest()

        # Only the temporary script copy trusts this synthetic fixture digest.
        # The repository script, pinned release archive, and installed library
        # are never changed or executed against real dependency source trees.
        replacement, count = re.subn(r"^expected=[0-9a-f]{64}$", f"expected={digest}",
                                     original, flags=re.MULTILINE)
        if count != 1:
            raise AssertionError(f"{kind}: cannot replace fixture checksum")
        script = scripts / f"build-{kind}.sh"
        script.write_text(replacement)
        stale = deps / source_name
        stale.mkdir()
        for filename in files:
            (stale / filename).write_text("STALE_UNVERIFIED_SOURCE\n")

        log = project / "calls.log"
        environment = os.environ.copy()
        environment["PATH"] = str(stubs) + os.pathsep + environment.get("PATH", "")
        environment["CUPID_FIXTURE_ROOT"] = str(project)
        environment["CUPID_FIXTURE_LOG"] = str(log)
        environment["CC"] = str(stubs / "cc")
        environment["AR"] = str(stubs / "ar")
        environment.pop("CUPID_FIXTURE_FAIL", None)
        stub(stubs / "curl", "raise RuntimeError('dependency test must not download files')")
        stub(stubs / "perl", """
import os, pathlib, sys
if pathlib.Path('Configure').read_bytes() != b'VERIFIED_OPENSSL_SOURCE\\n':
    raise RuntimeError('builder reused an unverified source directory')
with open(os.environ['CUPID_FIXTURE_LOG'], 'a') as log:
    log.write('verified Configure\\n')
prefix = next(arg.split('=', 1)[1] for arg in sys.argv if arg.startswith('--prefix='))
pathlib.Path(os.environ['CUPID_FIXTURE_ROOT'], 'prefix.txt').write_text(prefix)
""")
        stub(stubs / "make", """
import os, pathlib, sys
if os.environ.get('CUPID_FIXTURE_FAIL') == '1':
    sys.exit(7)
if sys.argv[-1] == 'install_sw':
    root = pathlib.Path(os.environ['CUPID_FIXTURE_ROOT'])
    prefix = pathlib.Path((root / 'prefix.txt').read_text())
    for value in sys.argv[1:-1]:
        if value.startswith('DESTDIR='):
            prefix = pathlib.Path(value.removeprefix('DESTDIR=')) / prefix.relative_to('/')
    if not prefix.is_relative_to(root):
        raise RuntimeError('install would leave the fixture checkout')
    (prefix / 'bin').mkdir(parents=True, exist_ok=True)
    executable = prefix / 'bin' / 'openssl'
    executable.write_text('#!/bin/sh\\nexit 0\\n')
    executable.chmod(0o755)
""")
        stub(stubs / "cc", """
import os, pathlib, sys
source = pathlib.Path(sys.argv[sys.argv.index('-c') + 1])
if source.read_bytes() != b'VERIFIED_SQLITE_SOURCE\\n':
    raise RuntimeError('builder reused an unverified source directory')
with open(os.environ['CUPID_FIXTURE_LOG'], 'a') as log:
    log.write('verified sqlite3.c\\n')
if os.environ.get('CUPID_FIXTURE_FAIL') == '1':
    sys.exit(7)
pathlib.Path(sys.argv[sys.argv.index('-o') + 1]).write_bytes(b'fixture object')
""")
        stub(stubs / "ar", """
import pathlib, sys
if pathlib.Path(sys.argv[3]).read_bytes() != b'fixture object':
    raise RuntimeError('archiver did not receive the compiled object')
pathlib.Path(sys.argv[2]).write_bytes(b'fixture static library')
""")

        def run(*arguments):
            return subprocess.run(["sh", str(script), *arguments], cwd=project, env=environment,
                                  capture_output=True, text=True, timeout=15)

        def clean():
            return not list(deps.glob(f"{kind}-build.*"))

        success = run()
        check(success.returncode == 0, f"{kind}: verified fixture failed: {success.stderr}")
        check(log.read_text().startswith("verified"), f"{kind}: compiler did not consume fresh source")
        check(all((stale / filename).read_text() == "STALE_UNVERIFIED_SOURCE\n"
                  for filename in files), f"{kind}: existing source files were changed")
        check(clean(), f"{kind}: successful build left a temporary source or lock")
        if kind == "sqlite":
            check((deps / "sqlite/include/sqlite3.h").read_bytes() == files["sqlite3.h"],
                  "sqlite: build did not install the verified header")
        else:
            developer_install = deps / "openssl/bin/openssl"
            developer_install.write_text("developer installation\n")
            staged = run("--staged")
            check(staged.returncode == 0, f"OpenSSL: staged build failed: {staged.stderr}")
            check((project / "prefix.txt").read_text() == "/usr/lib/cupidcoin/openssl",
                  "OpenSSL: staged runtime prefix depends on the checkout")
            check((deps / "openssl-stage/usr/lib/cupidcoin/openssl/bin/openssl").is_file(),
                  "OpenSSL: staged executable was not installed under DESTDIR")
            check(developer_install.read_text() == "developer installation\n",
                  "OpenSSL: staged build replaced the developer installation")
            check(clean(), "OpenSSL: staged build left a temporary source or lock")

        prior_calls = log.read_bytes()
        archive.write_bytes(pristine_archive + b"tamper")
        corrupt = run()
        check(corrupt.returncode != 0 and "checksum mismatch" in corrupt.stderr,
              f"{kind}: corrupt cached archive was not rejected")
        check(log.read_bytes() == prior_calls, f"{kind}: corrupt archive reached the compiler")
        check(clean(), f"{kind}: checksum failure retained the build lock")

        archive.write_bytes(pristine_archive)
        environment["CUPID_FIXTURE_FAIL"] = "1"
        failed = run()
        check(failed.returncode == 7, f"{kind}: compiler failure exit code was lost")
        check(clean(), f"{kind}: compiler failure left a temporary source or lock")
        environment.pop("CUPID_FIXTURE_FAIL")

        lock = deps / f"{kind}-build.lock"
        lock.mkdir()
        prior_calls = log.read_bytes()
        locked = run()
        check(locked.returncode != 0 and "build lock exists" in locked.stderr,
              f"{kind}: another build's lock did not exclude this invocation")
        check(lock.is_dir() and log.read_bytes() == prior_calls,
              f"{kind}: rejected invocation modified an active build")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--source-root", type=Path, default=Path(__file__).resolve().parents[1],
                        help="checkout containing the dependency scripts to test")
    arguments = parser.parse_args()
    for kind in ("openssl", "sqlite"):
        exercise(arguments.source_root.resolve(), kind)
    print(f"dependency builders: {checks} checks passed with synthetic archives and compiler stubs")


if __name__ == "__main__":
    main()
