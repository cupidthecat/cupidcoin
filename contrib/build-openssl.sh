#!/bin/sh
# Build a pinned OpenSSL locally without changing the system installation.
set -eu
project_dir=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
dependency_dir="$project_dir/.deps"
archive="$dependency_dir/openssl-3.5.10.tar.gz"
source_dir="$dependency_dir/openssl-3.5.10"
prefix="$dependency_dir/openssl"
expected=809c73022dfbda5dc7c6c6908cb838d59cbbace61c02f4e6b5cbf0b3c456ca03
mkdir -p "$dependency_dir"
if [ ! -f "$archive" ]; then
    curl --fail --location --proto '=https' --tlsv1.2 \
        https://github.com/openssl/openssl/releases/download/openssl-3.5.10/openssl-3.5.10.tar.gz \
        --output "$archive.part"
    mv "$archive.part" "$archive"
fi
actual=$(sha256sum "$archive" | cut -d ' ' -f 1)
if [ "$actual" != "$expected" ]; then
    printf '%s\n' 'OpenSSL archive checksum mismatch' >&2
    exit 1
fi
if [ ! -d "$source_dir" ]; then
    tar -xzf "$archive" -C "$dependency_dir"
fi
cd "$source_dir"
perl Configure --prefix="$prefix" --libdir=lib no-shared no-tests
make -j"${CUPID_BUILD_JOBS:-4}"
make install_sw
"$prefix/bin/openssl" version
