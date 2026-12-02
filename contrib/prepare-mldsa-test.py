#!/usr/bin/env python3
"""Prepare the pinned, test-only ML-DSA oracle without installing a provider."""

import argparse
import hashlib
import pathlib
import tarfile
import tempfile
import urllib.request


REVISION = "c9999d77599a9f0f0281ad745ad59a83f177b22c"
SHA256 = "188ab60e397777464eea17f718be9474f6c72c8f0902ca8b4c66ee94b15494f3"
URL = f"https://codeload.github.com/pq-code-package/mldsa-native/tar.gz/{REVISION}"
ROOT = pathlib.Path(__file__).resolve().parents[1]
DEPENDENCIES = ROOT / ".deps"
ARCHIVE = DEPENDENCIES / f"mldsa-native-{REVISION}.tar.gz"
DESTINATION = DEPENDENCIES / "mldsa-native"
MAX_ARCHIVE_BYTES = 8 * 1024 * 1024


def checked_archive(download):
    if not ARCHIVE.exists():
        if not download:
            raise ValueError("missing pinned archive; run contrib/prepare-mldsa-test.py")
        temporary = ARCHIVE.with_suffix(".part")
        with urllib.request.urlopen(URL, timeout=60) as response:
            if not response.url.startswith("https://"):
                raise ValueError("ML-DSA source download redirected away from HTTPS")
            data = response.read(MAX_ARCHIVE_BYTES + 1)
        if len(data) > MAX_ARCHIVE_BYTES or hashlib.sha256(data).hexdigest() != SHA256:
            raise ValueError("ML-DSA source archive checksum mismatch")
        with temporary.open("xb") as output:
            output.write(data)
        temporary.replace(ARCHIVE)
    if ARCHIVE.is_symlink() or not ARCHIVE.is_file():
        raise ValueError("ML-DSA archive must be a regular file")
    if ARCHIVE.stat().st_size > MAX_ARCHIVE_BYTES:
        raise ValueError("ML-DSA source archive exceeds its size limit")
    data = ARCHIVE.read_bytes()
    if len(data) > MAX_ARCHIVE_BYTES or hashlib.sha256(data).hexdigest() != SHA256:
        raise ValueError("ML-DSA source archive checksum mismatch")


def source_files():
    prefix = f"mldsa-native-{REVISION}/"
    result = {}
    with tarfile.open(ARCHIVE, "r:gz") as archive:
        for member in archive.getmembers():
            if not member.name.startswith(prefix):
                continue
            relative = pathlib.PurePosixPath(member.name[len(prefix):])
            if not relative.parts or (relative.parts[0] != "mldsa" and
                                      str(relative) not in ("LICENSE", "RELICENSE.md")):
                continue
            if relative.is_absolute() or ".." in relative.parts:
                raise ValueError("invalid path in ML-DSA source archive")
            if member.isdir():
                continue
            if not member.isfile() or relative in result:
                raise ValueError("unexpected file type in ML-DSA source archive")
            with archive.extractfile(member) as source:
                result[relative] = source.read()
    if pathlib.PurePosixPath("mldsa/mldsa_native.c") not in result:
        raise ValueError("ML-DSA archive is missing its aggregate source")
    return result


def verify(files):
    if DESTINATION.is_symlink() or not DESTINATION.is_dir():
        raise ValueError("missing ML-DSA test sources; run contrib/prepare-mldsa-test.py")
    observed = set()
    for item in DESTINATION.rglob("*"):
        if item.is_symlink():
            raise ValueError("ML-DSA source tree contains a symbolic link")
        if item.is_dir():
            continue
        relative = pathlib.PurePosixPath(item.relative_to(DESTINATION).as_posix())
        if (not item.is_file() or relative not in files or
                item.stat().st_size != len(files[relative]) or item.read_bytes() != files[relative]):
            raise ValueError(f"ML-DSA test source differs from pinned archive: {relative}")
        observed.add(relative)
    if observed != files.keys():
        raise ValueError("ML-DSA test source tree is incomplete")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--verify-only", action="store_true",
                        help="verify local source bytes without downloading or changing files")
    arguments = parser.parse_args()
    if arguments.verify_only:
        checked_archive(False)
        verify(source_files())
        return
    DEPENDENCIES.mkdir(exist_ok=True)
    lock = DEPENDENCIES / "mldsa-test-prepare.lock"
    try:
        lock.mkdir()
    except FileExistsError as error:
        raise ValueError("ML-DSA source preparation is already locked") from error
    try:
        checked_archive(True)
        files = source_files()
        if not DESTINATION.exists() and not DESTINATION.is_symlink():
            with tempfile.TemporaryDirectory(prefix="mldsa-test.", dir=DEPENDENCIES) as temporary:
                stage = pathlib.Path(temporary) / "source"
                stage.mkdir()
                for relative, contents in files.items():
                    target = stage / relative
                    target.parent.mkdir(parents=True, exist_ok=True)
                    target.write_bytes(contents)
                stage.rename(DESTINATION)
        verify(files)
    finally:
        lock.rmdir()
    print(f"Verified mldsa-native v2.1.0 test sources ({REVISION})")


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, tarfile.TarError) as error:
        raise SystemExit(str(error)) from error
