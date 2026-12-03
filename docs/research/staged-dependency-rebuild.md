# Rebuilding the Linux node and its dependencies

The hosted relocation check builds the node and history utility twice with the same compiled
OpenSSL and SQLite libraries. The dependency rebuild check also compiles both
libraries in each directory. Run it from the Git revision under review.

```sh
CC=gcc CXX=g++ CUPID_BUILD_JOBS=4 \
  python3 contrib/check-node-rebuild.py --rebuild-dependencies
```

The checker archives the current commit and extracts it at two paths. The
builders check the pinned source archives in each tree. The second tree can
reuse the downloaded archives, and it compiles its own libraries. Both builds
use the commit's timestamp as `SOURCE_DATE_EPOCH`. The checker prints SHA-256
digests and compares both libraries and both executables byte for byte.

The OpenSSL staging build uses `/usr/lib/cupidcoin/openssl` for its compiled
runtime paths. OpenSSL's `DESTDIR` prepends a private staging root to install
paths, so the checker needs neither root access nor files in that system
directory. This setting is specific to the staged build. [OpenSSL build and installation options](https://github.com/openssl/openssl/blob/openssl-3.5.10/INSTALL.md#additional-directories)

## December 3, 2026 comparison

Two clean builds used Ubuntu 24.04 x86-64 under WSL 2, GCC 13.3.0,
GNU binutils 2.42 and CMake 3.28.3. Both started from CupidCoin revision
`ebcfbd1469ab5c5169f17485e94879831d0cf58b` and pinned OpenSSL 3.5.10 and
SQLite 3.54.1 archives. The regular dependency builds produced different
OpenSSL archives and executables. SQLite matched. `openssl version -d -e -m`
showed that the OpenSSL builds embedded their respective checkout paths for
configuration, engines and provider modules.

In the staged rerun, the archives and node executable matched in both build
directories.

| Artifact | Shared SHA-256 |
| --- | --- |
| `libcrypto.a` | `4b690d8251aa3ab4a51d96f32c334e11dec50c4dbf8d92645514d97f20c33b2c` |
| `libsqlite3.a` | `231a901ebb8d1005a4ea582fbf19cf77e6416ea2c60d9dbc58f2ce099fa48b43` |
| `cupidcoin` | `356f2d3d78f5f2910598dec1e1984713820bb4c10aecaf8cbee99b21c5da8cbf` |

These hashes describe that source revision and toolchain. A release still
needs a pinned toolchain and runtime baseline, independent rebuilders,
installer or package comparisons and results for each supported target.
