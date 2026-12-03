# Hybrid key exchange and peer authentication

December 3, 2026

An encrypted peer connection has two distinct requirements. Key exchange
protects the traffic key from a passive observer. Authenticating a public key
already trusted by the client protects the link from a peer impersonator.
Block and transaction validation remains independent of both. Encrypting a
link cannot establish that an operator is independent or that they will
deliver the most-work valid chain.

RFC 10024 specifies the `X25519MLKEM768` hybrid group for TLS 1.3. Its
client and server shares are 1,216 and 1,120 bytes. Those lengths exclude
TLS framing, extensions, certificate data and signatures. Standalone ML-KEM
key exchange and ML-DSA authentication had separate IETF drafts on the review
date. The latter does not define how a cryptocurrency discovers which public
keys to trust. [RFC 10024](https://www.rfc-editor.org/rfc/rfc10024.html)
[Standalone ML-KEM draft, revision 11](https://datatracker.ietf.org/doc/html/draft-ietf-tls-mlkem-11)
[ML-DSA authentication draft, revision 6](https://datatracker.ietf.org/doc/html/draft-ietf-tls-mldsa-06)

## Loopback experiment

Run from the checkout after building the pinned OpenSSL release:

```sh
python3 contrib/probe-peer-tls.py .deps/openssl/bin/openssl
```

The probe ran on Ubuntu 24.04 under WSL 2 with OpenSSL 3.5.10 on both ends.
It starts short-lived servers on kernel-assigned IPv4 loopback ports and
requires TLS 1.3, the hybrid group and an application protocol identifier.
Each accepted client verifies the supplied fixture certificate and hostname
and receives a response. The ephemeral certificates and private keys live
in a private temporary directory. The fixture uses a single configured trust
anchor and disables session tickets at the server.

| Client and server configuration | Observed result |
| --- | --- |
| Hybrid group with Ed25519 certificate and handshake signature | Handshake and application request accepted |
| Hybrid group with ML-DSA-65 certificate and handshake signature | Handshake and application request accepted |
| Client offers only X25519 to the hybrid-only listener | Handshake rejected |
| Client offers only Ed25519 to the ML-DSA-only listener | Handshake rejected |
| Client trusts only an unrelated certificate | Certificate verification rejected |
| Client offers an incompatible application protocol | Handshake rejected |

The generated Ed25519 and ML-DSA-65 certificates were 334 and 5,524 DER
bytes in the observed sample. Those sizes depend on certificate fields and
are separate from the total handshake bytes. The probe uses one provider and
one implementation at both ends. It establishes local interoperability
between these OpenSSL processes and checks explicit policy rejections.
Independent interoperability, wire conformance and resource measurements
remain open.

## Implications for the node

Pinned operator identities can serve explicitly configured peers without a
mandatory certificate authority. They require a way to obtain, rotate and
revoke the expected key independently of the peer's own claim. TLS raw public
keys could avoid X.509 certificate overhead, while retaining that same
key-binding requirement. For peers discovered without an existing key binding,
first-contact encryption can protect against a passive observer. Active
impersonation and eclipse resistance still need separate measures.
[RFC 7250](https://www.rfc-editor.org/rfc/rfc7250.html)

The next implementation experiment should evaluate a separate opt-in test
listener with explicit hybrid group configuration and an out-of-band peer key
binding. Give the TLS handshake its own deadline, connection entitlement and
memory measurements before sharing the public peer service. Keep transport
identity keys separate from wallet keys. Apply the existing full network and
genesis greeting and continue independent consensus validation inside the
encrypted channel. A peer configured to require encryption should fail if the
handshake cannot complete. The current plaintext wire and this probe do not
define an automatic transport selection policy.
