#!/bin/sh
# Build a pinned OpenSSL locally without changing the system installation.
set -eu
project_dir=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
dependency_dir="$project_dir/.deps"
archive="$dependency_dir/openssl-3.5.10.tar.gz"
prefix="$dependency_dir/openssl"
stage=
if [ "$#" -eq 1 ] && [ "$1" = --staged ]; then
    # Keep runtime paths independent of the checkout. DESTDIR only affects installation.
    prefix=/usr/lib/cupidcoin/openssl
    stage="$dependency_dir/openssl-stage"
elif [ "$#" -ne 0 ]; then
    printf '%s\n' 'Usage: build-openssl.sh [--staged]' >&2
    exit 2
fi
expected=809c73022dfbda5dc7c6c6908cb838d59cbbace61c02f4e6b5cbf0b3c456ca03
mkdir -p "$dependency_dir"
lock="$dependency_dir/openssl-build.lock"
if ! mkdir "$lock" 2>/dev/null; then
    printf '%s\n' 'OpenSSL build lock exists; check for an active build before removing it' >&2
    exit 1
fi
build_dir=
cleanup() {
    case "$build_dir" in
        "$dependency_dir"/openssl-build.*) rm -rf -- "$build_dir" ;;
    esac
    rmdir "$lock"
}
trap cleanup 0
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM
if [ ! -f "$archive" ]; then
    curl --fail --location --proto '=https' --tlsv1.2 \
        https://github.com/openssl/openssl/releases/download/openssl-3.5.10/openssl-3.5.10.tar.gz \
        --output "$archive.part"
    mv "$archive.part" "$archive"
fi
if command -v sha256sum >/dev/null 2>&1; then
    actual=$(sha256sum "$archive" | cut -d ' ' -f 1)
else
    actual=$(shasum -a 256 "$archive" | cut -d ' ' -f 1)
fi
if [ "$actual" != "$expected" ]; then
    printf '%s\n' 'OpenSSL archive checksum mismatch' >&2
    exit 1
fi
# Build only files freshly extracted from the verified archive. Existing
# developer source directories are neither trusted nor changed by this script.
build_dir=$(mktemp -d "$dependency_dir/openssl-build.XXXXXXXX")
tar -xzf "$archive" -C "$build_dir" --strip-components=1
cd "$build_dir"
perl Configure --prefix="$prefix" --libdir=lib no-shared no-tests
make -j"${CUPID_BUILD_JOBS:-4}"
if [ -n "$stage" ]; then
    make "DESTDIR=$stage" install_sw
else
    make install_sw
fi
"$stage$prefix/bin/openssl" version
