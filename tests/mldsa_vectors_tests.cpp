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
} // namespace

int main(int argc, char** argv) {
    try {
        if (argc != 2) throw cupid::Error("usage: mldsa_vectors_tests FIXTURE");
        cupid::require_crypto();
        known_answers(mldsa_test::load_vectors(argv[1]));
        std::cout << "ML-DSA-65 known answers: 25 NIST keygen, 30 NIST siggen, 15 NIST sigver, "
                     "210 Wycheproof sigver; " << mldsa_test::checks << " checks passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "ML-DSA-65 known answers failed: " << error.what() << '\n';
        return 1;
    }
}
