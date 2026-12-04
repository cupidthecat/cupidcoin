// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "mldsa_vectors.hpp"
#include <openssl/core_names.h>
#include <iostream>

namespace {
using namespace mldsa_test;

void known_answers(const Vectors& vectors) {
    for (const auto& vector : vectors.keygen) {
        auto key = generate_seeded_key(vector.seed);
        const auto label = case_name("NIST keygen", vector.id);
        check(export_key(key.get(), OSSL_PKEY_PARAM_PUB_KEY, PUBLIC_KEY_BYTES) == vector.public_key,
              label + " public key differs");
        check(export_key(key.get(), OSSL_PKEY_PARAM_PRIV_KEY, PRIVATE_KEY_BYTES) == vector.private_key,
              label + " expanded private key differs");
    }
    for (const auto& vector : vectors.signing) {
        auto key = import_private_key(vector.public_key, vector.private_key);
        const auto label = case_name("NIST siggen", vector.id);
        const auto signature = sign_vector(key.get(), vector);
        check(signature == vector.signature, label + " signature differs");
        check(openssl_verify({vector.id, true, vector.public_key, vector.message, vector.context, signature}),
              label + " generated signature does not verify");
    }
    for (const auto& vector : vectors.verification)
        check(openssl_verify(vector) == vector.valid, case_name("NIST sigver", vector.id));
    for (const auto& vector : vectors.wycheproof)
        check(openssl_verify(vector) == vector.valid, case_name("Wycheproof sigver", vector.id));
}

void context_boundary(const KeygenVector& key_vector) {
    const auto vector = context_boundary_vector(key_vector);
    auto key = import_private_key(vector.public_key, vector.private_key);
    VerificationVector verification{
        vector.id, true, vector.public_key, vector.message, vector.context, sign_vector(key.get(), vector)};
    check(openssl_verify(verification), "OpenSSL rejected a valid signature with a 255-byte context");

    verification.context.back() ^= 1;
    check(!openssl_verify(verification), "OpenSSL ignored a change to the last context byte");
    verification.context.pop_back();
    check(!openssl_verify(verification), "OpenSSL accepted a truncated context");

    verification.context = vector.context;
    verification.context.push_back(0xff);
    check_oversized_signing_context(key.get(), verification.context);
    check(!openssl_verify(verification), "OpenSSL accepted a 256-byte context");
}
} // namespace

int main(int argc, char** argv) {
    try {
        if (argc != 2) throw cupid::Error("usage: mldsa_vectors_tests FIXTURE");
        cupid::require_crypto();
        const auto vectors = mldsa_test::load_vectors(argv[1]);
        known_answers(vectors);
        context_boundary(vectors.keygen.front());
        std::cout << "ML-DSA-65 known answers: 25 NIST keygen, 30 NIST siggen, 15 NIST sigver, "
                     "210 Wycheproof sigver and EVP context boundary; " << mldsa_test::checks
                  << " checks passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "ML-DSA-65 known answers failed: " << error.what() << '\n';
        return 1;
    }
}
