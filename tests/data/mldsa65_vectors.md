# ML-DSA-65 verification fixtures

The binary fixture contains public test data from NIST ACVP and Project
Wycheproof. All included seeds and private keys are public test material.
`mldsa65_vectors.json` records the exact upstream revisions, source URLs,
SHA-256 digests, group selection and resulting fixture digest.

On December 1, 2026, the selected data was converted from upstream hexadecimal
JSON fields to the `CUPMLDS1` binary format. The cryptographic inputs and expected
results were preserved. NIST's complete notice is in `LICENSE.NIST`, and
Wycheproof's Apache 2.0 license is in `LICENSE.Wycheproof`.

## Included cases

| Source | Selection | Cases |
| --- | --- | ---: |
| NIST key generation | ML-DSA-65 group 2; compare both expanded private and public keys | 25 |
| NIST signature generation | External pure ML-DSA-65 groups 3 and 15; deterministic and supplied per-message randomness | 30 |
| NIST signature verification | External pure ML-DSA-65 group 3; 3 valid and 12 invalid signatures | 15 |
| Wycheproof verification | Complete ML-DSA-65 verification file; 79 valid and 131 invalid signatures | 210 |

The Wycheproof cases include hint ordering, repeated hints, nonzero hint
padding, hint counts that can expose buffer overruns, exact signature and key
lengths, context limits, norm violations and boundary values. An absent `ctx`
field specifies an empty context. No cases are skipped based on the provider's
answer.

## Reproduction

From the repository root:

```sh
python3 tests/data/generate_mldsa65_vectors.py --download --check
python3 contrib/prepare-mldsa-test.py
cmake -S . -B build -DCUPID_CRYPTO_INTEROP=ON
cmake --build build -j4
ctest --test-dir build --output-on-failure -R mldsa
```

Supply the normal OpenSSL and SQLite CMake paths when using local dependencies.
The generator caches checked source JSON under `.deps/crypto-vector-inputs`.
Without `--check`, it rewrites the binary fixture and its metadata from those
checked inputs. The C++ fixture loader also pins the complete binary digest,
requires all recorded case counts and rejects truncation or trailing data.

`mldsa_vectors` runs the cases through OpenSSL. `mldsa_interop` also runs them
through mldsa-native v2.1.0, built with its portable C arithmetic and SHAKE
implementation. The oracle is linked only into the test executable. Sanitizer
builds instrument it alongside the test code. Configuration and every oracle
build fail if the requested source is absent or differs from its pinned archive.

The interoperability test verifies actual `KeyPair::sign` outputs independently
and checks independent signatures with CupidCoin's production verifier. It
uses eleven message lengths, checks wrong and empty contexts, rejects tampered
and noncanonical signatures, and validates a complete transaction signed with
the independent implementation. Fixed signing randomness is confined to test
helpers. Production key generation and signing retain their existing entropy
sources.

These tests cover one parameter set and the implemented pure ML-DSA mode. They
do not establish FIPS validation, an independent security audit, exhaustive
side-channel coverage or the security of a future wallet derivation scheme.
