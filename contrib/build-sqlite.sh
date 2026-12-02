#!/bin/sh
# Build the pinned SQLite amalgamation into the checkout without a system install.
set -eu
project_dir=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
dependency_dir="$project_dir/.deps"
archive="$dependency_dir/sqlite-autoconf-3540100.tar.gz"
prefix="$dependency_dir/sqlite"
# SQLite publishes this SHA3-256 digest on its download page.
expected=b6ced585c750916b1052667239a12c25a7ff34e7f06e1e6e01ecb0427657d9c4
mkdir -p "$dependency_dir"
lock="$dependency_dir/sqlite-build.lock"
if ! mkdir "$lock" 2>/dev/null; then
    printf '%s\n' 'SQLite build lock exists; check for an active build before removing it' >&2
    exit 1
fi
build_dir=
cleanup() {
    case "$build_dir" in
        "$dependency_dir"/sqlite-build.*) rm -rf -- "$build_dir" ;;
    esac
    rmdir "$lock"
}
trap cleanup 0
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM
if [ ! -f "$archive" ]; then
    curl --fail --location --proto '=https' --tlsv1.2 \
        https://www.sqlite.org/2026/sqlite-autoconf-3540100.tar.gz \
        --output "$archive.part"
    mv "$archive.part" "$archive"
fi
actual=$(python3 -c 'import hashlib, pathlib, sys; print(hashlib.sha3_256(pathlib.Path(sys.argv[1]).read_bytes()).hexdigest())' "$archive")
if [ "$actual" != "$expected" ]; then
    printf '%s\n' 'SQLite archive checksum mismatch' >&2
    exit 1
fi
build_dir=$(mktemp -d "$dependency_dir/sqlite-build.XXXXXXXX")
tar -xzf "$archive" -C "$build_dir" --strip-components=1
compiler=${CC:-cc}
archiver=${AR:-ar}
"$compiler" -O2 -fPIC -DSQLITE_THREADSAFE=1 -DSQLITE_DQS=0 \
    -DSQLITE_OMIT_LOAD_EXTENSION -c "$build_dir/sqlite3.c" -o "$build_dir/sqlite3.o"
"$archiver" rcs "$build_dir/libsqlite3.a" "$build_dir/sqlite3.o"
install -d "$prefix/include" "$prefix/lib"
install -m 0644 "$build_dir/sqlite3.h" "$build_dir/sqlite3ext.h" "$prefix/include/"
install -m 0644 "$build_dir/libsqlite3.a" "$prefix/lib/"
printf '%s\n' 'Built SQLite 3.54.1 (static library, extension loading disabled)'
