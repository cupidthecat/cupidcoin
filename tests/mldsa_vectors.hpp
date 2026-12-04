// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "cupid/crypto.hpp"
#include <openssl/evp.h>
#include <filesystem>
#include <memory>
#include <string>

namespace mldsa_test {
using namespace cupid;
inline constexpr std::size_t PRIVATE_KEY_BYTES = 4032;
inline constexpr std::size_t MAX_CONTEXT_BYTES = 255;
inline std::size_t checks = 0;

void check(bool condition, const std::string& message);
using Pkey = std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>;

struct KeygenVector {
    std::uint32_t id;
    Bytes seed, public_key, private_key;
};
struct SigningVector {
    std::uint32_t id;
    bool deterministic;
    Bytes public_key, private_key, message, context, randomness, signature;
};
struct VerificationVector {
    std::uint32_t id;
    bool valid;
    Bytes public_key, message, context, signature;
};
struct Vectors {
    std::vector<KeygenVector> keygen;
    std::vector<SigningVector> signing;
    std::vector<VerificationVector> verification, wycheproof;
};

/** Read the complete pinned fixture; corruption or omitted cases is an error. */
Vectors load_vectors(const std::filesystem::path& path);
Pkey generate_seeded_key(std::span<const Byte> seed);
Pkey import_private_key(std::span<const Byte> public_key, std::span<const Byte> private_key);
Bytes export_key(EVP_PKEY* key, const char* name, std::size_t size);
/** Fixed randomness belongs only to the known-answer tests, never to KeyPair. */
Bytes sign_vector(EVP_PKEY* key, const SigningVector& vector);
/** Use a public test key and a binary context at the FIPS 204 length limit. */
SigningVector context_boundary_vector(const KeygenVector& key);
void check_oversized_signing_context(EVP_PKEY* key, std::span<const Byte> context);
bool openssl_verify(const VerificationVector& vector);
std::string case_name(const char* suite, std::uint32_t id);
} // namespace mldsa_test
