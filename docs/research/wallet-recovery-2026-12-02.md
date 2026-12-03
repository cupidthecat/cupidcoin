# Wallet recovery and publication boundaries

Recorded: December 2, 2026. The source audit used `e1b4b1fd944b10b139ca3151abe3a41e3af2d07d`. [Issue #25](https://github.com/cupidthecat/cupidcoin/issues/25) covers the supported Linux repair; [issue #26](https://github.com/cupidthecat/cupidcoin/issues/26) tracks publication requirements before additional platforms are supported. Runtime evidence is recorded separately for the tested implementation revision.

## Recovery must not depend on a healthy blockchain database

At the audited revision, [`main.cpp`](https://github.com/cupidthecat/cupidcoin/blob/e1b4b1fd944b10b139ca3151abe3a41e3af2d07d/src/main.cpp) constructs `Node` before handling wallet creation, address inspection, backup, restore and migration. The [`Node` constructor](https://github.com/cupidthecat/cupidcoin/blob/e1b4b1fd944b10b139ca3151abe3a41e3af2d07d/src/node.cpp) loads chainstate and pending transactions. The legacy block-log object also takes the node's data-directory lock. These are unnecessary dependencies for recovering a private key from an intact encrypted file.

Consequently, a corrupt required-chainstate marker, missing authoritative database, malformed mempool or running node can prevent a wallet-only operation. Node construction also happens before the wallet command checks its arguments and password, so a rejected wallet command can initialize or change unrelated node files. These are source-confirmed control-flow defects; they do not imply a cryptographic failure in the wallet container.

The repair dispatches wallet-only operations before node construction and validates their argument counts before filesystem mutations. It must preserve durable creation of missing directory ancestors, which the old path obtained through `BlockLog`. Existing directory permissions must not be silently changed. A source wallet or backup remains intact, and an occupied destination is refused even if its contents are corrupt.

## A separate wallet lock preserves the two-name invariant

The encrypted and plaintext test formats use different filenames. Without a shared lock, two initializers could each observe that the other filename is absent and publish different keys. No-replacement publication protects an individual destination, not this cross-filename decision.

Use a stable, owner-controlled wallet lock for operations involving those names. Reject symlinks and unsafe file ownership/permissions. Do not unlink the lock during routine cleanup: a new inode at the same path could give two processes different locks. Linux [`flock`](https://man7.org/linux/man-pages/man2/flock.2.html) associates locks with open file descriptions and releases them when the relevant descriptors close. A nonblocking exclusive lock provides a clear busy result. This coordinates cooperating wallet commands; it does not protect a compromised host or an older executable that ignores the protocol.

Wallet-only recovery should remain available while a node holds its separate blockchain lock. Network serving does not need to retain secret wallet material or hold the wallet lock for its lifetime.

## Supported Linux publication

The inspected [`crypto.cpp`](https://github.com/cupidthecat/cupidcoin/blob/e1b4b1fd944b10b139ca3151abe3a41e3af2d07d/src/crypto.cpp) already creates a private exclusive temporary file, handles short/interrupted writes, flushes the file, publishes through `renameat2(RENAME_NOREPLACE)`, and flushes the containing directory. Linux documents that [`fsync` on the file does not by itself persist its directory entry](https://man7.org/linux/man-pages/man2/fsync.2.html). [`RENAME_NOREPLACE`](https://man7.org/linux/man-pages/man2/rename.2.html) rejects an occupied destination and depends on filesystem support. The current Linux code fails if that operation is unavailable.

The writable descriptor was closed by a destructor that discarded errors. This is a confirmed reporting gap, not a demonstration of lost bytes after successful synchronization. Linux's [`close` documentation](https://man7.org/linux/man-pages/man2/close.2.html) recommends checking the result and explains why a failed close must not be retried: the descriptor may already have been released and reused. Check writable-file close before publication and invalidate the RAII handle even when close reports failure.

Creation and backup reported the in-memory key's identity immediately after saving; migration and restore already reopened their result and checked the owner commitment. Apply a common success check so a newly published encrypted file must reload and reproduce the expected public identity. Reading through the OS cache does not prove that storage will survive power loss.

Before publication, a failed operation may remove only the temporary file it created. After publication, preserve the final file even if directory synchronization or a later check fails. Return an explicit error that the file exists but durability or verification could not be confirmed. Do not turn an uncertain result into silent success, and do not delete arbitrary stale temporary files left by an interrupted process.

This work preserves the version-one wallet encoding, Argon2id parameters, AES-GCM authentication and ML-DSA key/signature semantics. It changes recovery control flow and filesystem handling.

## macOS wallet storage

The original POSIX fallback used `linkat` followed by `unlinkat`. An interruption between operations could leave the final wallet with an extra hard link, which the loader rejects. macOS now publishes a new file with `renameatx_np(RENAME_EXCL)` against the open parent directory. The filesystem must support exclusive rename. The existing-file, owner, mode and single-link checks still apply. Extended ACL grants can override a private BSD mode on Darwin, so the storage path also checks for those grants on wallet files, the lock and the destination directory. Deny-only ACL entries are allowed. [Apple rename documentation](https://github.com/apple-oss-distributions/xnu/blob/main/bsd/man/man2/rename.2) · [Apple ACL implementation](https://github.com/apple-oss-distributions/Libc/blob/main/posix1e/acl_file.c)

The macOS path requests `F_FULLFSYNC` on the temporary file, checks close, publishes, and then checks `fsync` on the directory. A failure after publication leaves the result in place and returns an error. The file flush requests a storage-device barrier. Directory synchronization and process-exit tests do not demonstrate crash recovery after a physical power cut. [Apple fsync documentation](https://developer.apple.com/library/archive/documentation/System/Conceptual/ManPages_iPhoneOS/man2/fsync.2.html)

The `CUPID_WALLET_STORAGE_TESTS_ONLY` CMake option builds the storage and deterministic wallet recovery suites without the transport or GUI. The native macOS workflow runs both suites on APFS with the pinned dependencies. It exercises the existing encrypted format fixture, source preservation, wrong passphrases, collision handling, passphrase rotation, process exits on both sides of publication, and ACL grants on paths with private BSD modes. [macOS wallet storage workflow](https://github.com/cupidthecat/cupidcoin/actions/workflows/macos-wallet-storage.yml)

The macOS evidence covers the storage component. The full node and Qt client still need their native macOS port and tests.

## Windows wallet storage

The original Windows writer opened the final filename before writing. An interruption could leave an incomplete file that blocked retry. The NTFS implementation creates an owner-only sibling file, flushes it and verifies its bytes before publishing it with `SetFileInformationByHandle(FileRenameInfo)`. Fresh publication refuses an occupied destination. Rotation verifies the expected original bytes while callers hold the wallet lock. An interruption after rename leaves the complete wallet under the final name. The writer checks the directory flush and closing the file handle, and reports errors after publication without deleting the result. [Microsoft rename documentation](https://learn.microsoft.com/en-us/windows/win32/api/winbase/ns-winbase-file_rename_info) · [Microsoft flush documentation](https://learn.microsoft.com/en-us/windows/win32/api/fileapi/nf-fileapi-flushfilebuffers)

Windows requires local NTFS, a protected owner-only DACL and one link on each wallet file. The destination directory may be owned by the current user, SYSTEM or the local Administrators group. Its DACL must restrict changes to those principals. The backend rejects reparse points at the file or destination-directory handle and keeps the normalized volume path's ancestors open without delete sharing during publication. Cleanup of a failed write targets its open temporary file. The stable lock file coordinates cooperating wallet processes and survives close. [Microsoft file-opening documentation](https://learn.microsoft.com/en-us/windows/win32/api/fileapi/nf-fileapi-createfilew)

The Windows offline test build includes the deterministic vault used by the wallet. It checks process interruptions, retention of the original on interrupted replacement, directory flush failures, backup and restore, issuance counters, the independent encrypted wallet fixture, the ML-DSA vectors, and codec and seed recovery tests. The Windows hosted job uses x64 MSVC and pinned OpenSSL. Process exits exercise Windows handle cleanup and publication boundaries. Power-loss recovery still depends on the storage device and filesystem and needs separate validation. The native Windows node, Qt client and ARM64 qualification remain open. [Windows wallet storage workflow](https://github.com/cupidthecat/cupidcoin/actions/workflows/windows-wallet-storage.yml) · [Issue #26](https://github.com/cupidthecat/cupidcoin/issues/26)

## Validation requirements and limits

Use disposable wallets to test recovery with damaged chainstate/mempool data and while a node is running. Compare every unrelated preexisting file and every source wallet/backup before and after the command. Restoration must reproduce the public key and owner commitment and permit signing; occupied targets and wrong passwords must fail without replacement.

Exercise file writes, synchronization, close and publication failures at a narrow filesystem test boundary. Stop child processes at defined temporary-write and publication boundaries, then require the final destination to be either absent or a complete authenticated wallet. Preserve the source and distinguish an interrupted process from simulated power loss: the former leaves the kernel and its caches running. Tests must also check concurrent initialization/migration and retain the independent wallet-format fixture.

These checks do not supply deterministic recovery, address rotation, transaction history, password rotation, a graphical interface or independent security review. Those requirements remain under the production-wallet parent issue.
