# Frame checksum memory use

The wire checksum commits to the four-byte little-endian network identifier, one message-type byte and the payload, under the existing `CupidCoin/wire/v1` hash tag. The first 16 bytes of the SHA3-384 digest are carried in the frame header. The old implementation assembled the transcript in a vector before hashing. At the 4 MiB block limit, the vector requested at least 4,194,309 bytes in addition to the retained payload.

OpenSSL's [EVP digest interface](https://docs.openssl.org/3.5/man3/EVP_DigestInit/) permits successive calls to `EVP_DigestUpdate` on one context. The implementation supplies the tag length, tag, five-byte wire prefix and borrowed payload in order. It checks initialization, each update, finalization and digest length. No wire version, checksum byte, consensus rule or frame allowance changes. The checksum detects accidental or malformed data; it is not a peer authentication mechanism.

The `wire_checksum` test compares empty, 41-byte and maximum-size frames against independent Python SHA3-384 vectors. A test-only allocation guard rejects ordinary C++ allocations of 4 MiB or larger while encoding and checking the already allocated frame. The test also rejects a changed network identifier and a changed final payload byte. The expected values can be reproduced with `hashlib.sha3_384` over `struct.pack('<I', len(tag)) + tag + struct.pack('<I', network) + bytes([type]) + payload`; the maximum-size fixture uses byte `i % 251` at offset `i`.

The removed allocation is a transcript buffer, not a whole-process memory measurement. OpenSSL context allocations, temporary encodings, decoded blocks, database work, peer metadata and kernel buffers still have their own costs. The retained-frame budget is unchanged, and public network operation still needs the work in issue [#4](https://github.com/cupidthecat/cupidcoin/issues/4).

## Validation

On Linux under WSL, GCC 13.3.0 Release and Clang 18.1.3 Debug with address and undefined-behavior sanitizers each passed all 33 configured CTest suites (44.72 and 57.06 seconds respectively). Both builds used OpenSSL 3.5.10 and SQLite 3.54.1. The isolated IPv4/IPv6 namespace suites ran and passed in both configurations. The dedicated wire test passed in both builds; replacing the wire object with the one from `67b24ac` made the same test fail with `std::bad_alloc` at the allocation guard. The independent ML-DSA library option and parser fuzzers were not enabled in these local runs.
