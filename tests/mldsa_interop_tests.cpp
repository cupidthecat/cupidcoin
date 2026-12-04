// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "mldsa_vectors.hpp"
#include "cupid/codec.hpp"
#include "cupid/consensus.hpp"
#include "cupid/wallet_derivation.hpp"
#include <mldsa_native.h>
#include <algorithm>
#include <array>
#include <iostream>

namespace {
using namespace mldsa_test;
static_assert(PUBLIC_KEY_BYTES == MLDSA65_PUBLICKEYBYTES);
static_assert(PRIVATE_KEY_BYTES == MLDSA65_SECRETKEYBYTES);
static_assert(SIGNATURE_BYTES == MLDSA65_BYTES);

Bytes application_context() {
    return {SIGNING_CONTEXT.begin(), SIGNING_CONTEXT.end()};
}

/** The test oracle uses its own polynomial arithmetic and SHAKE implementation. */
Bytes native_sign(std::span<const Byte> private_key, std::span<const Byte> message,
                  std::span<const Byte> context, std::span<const Byte> randomness) {
    check(private_key.size() == PRIVATE_KEY_BYTES && randomness.size() == 32 &&
              context.size() <= MAX_CONTEXT_BYTES,
          "invalid native test signing input");
    // FIPS 204 Algorithm 2: pure ML-DSA encodes 0 || len(ctx) || ctx || message.
    Bytes prefix{0, static_cast<Byte>(context.size())};
    prefix.insert(prefix.end(), context.begin(), context.end());
    Bytes signature(SIGNATURE_BYTES);
    check(cupid_test_mldsa65_signature_internal(signature.data(), message.data(), message.size(),
          prefix.data(), prefix.size(), randomness.data(), private_key.data(), 0) == 0,
          "mldsa-native signing failed");
    return signature;
}

bool native_verify(const VerificationVector& vector) {
    // mldsa-native's C API takes fixed-size key/signature arrays. Framing checks
    // belong at this adapter boundary before it can read those buffers.
    if (vector.public_key.size() != PUBLIC_KEY_BYTES || vector.signature.size() != SIGNATURE_BYTES)
        return false;
    const auto result = cupid_test_mldsa65_verify(vector.signature.data(), vector.message.data(),
        vector.message.size(), vector.context.data(), vector.context.size(), vector.public_key.data());
    check(result == 0 || result == MLD_ERR_INVALID_SIGNATURE || result == MLD_ERR_INVALID_ARG,
          "mldsa-native verification encountered an operational failure");
    return result == 0;
}

void native_known_answers(const Vectors& vectors) {
    for (const auto& vector : vectors.keygen) {
        Bytes public_key(PUBLIC_KEY_BYTES), private_key(PRIVATE_KEY_BYTES);
        const auto label = case_name("native NIST keygen", vector.id);
        check(cupid_test_mldsa65_keypair_internal(public_key.data(), private_key.data(), vector.seed.data()) == 0,
              label + " failed");
        check(public_key == vector.public_key, label + " public key differs");
        check(private_key == vector.private_key, label + " private key differs");
        const MldsaSeed seed(vector.seed);
        const auto production = KeyPair::from_seed(seed, key_commitment(vector.public_key));
        check(production.public_key() == public_key,
              label + " production seed import differs from the independent implementation");
        const auto retained = production.recovery_seed();
        check(retained && std::equal(retained->bytes().begin(), retained->bytes().end(), vector.seed.begin()),
              label + " production seed export differs");
        const Bytes message{'s','e','e','d','-','r','e','c','o','v','e','r','y',0,0xff};
        const auto signature = production.sign(message);
        check(native_verify({vector.id, true, public_key, message, application_context(), signature}),
              label + " production restored-key signature rejected independently");
    }
    for (const auto& vector : vectors.signing) {
        const auto signature = native_sign(vector.private_key, vector.message, vector.context, vector.randomness);
        const auto label = case_name("native NIST siggen", vector.id);
        check(signature == vector.signature, label + " signature differs");
        check(openssl_verify({vector.id, true, vector.public_key, vector.message, vector.context, signature}),
              label + " rejected by OpenSSL");
    }
    for (const auto& vector : vectors.verification)
        check(native_verify(vector) == vector.valid, case_name("native NIST sigver", vector.id));
    for (const auto& vector : vectors.wycheproof)
        check(native_verify(vector) == vector.valid, case_name("native Wycheproof sigver", vector.id));
}

void context_boundary_interoperability(const KeygenVector& key_vector) {
    const auto vector = context_boundary_vector(key_vector);
    auto key = import_private_key(vector.public_key, vector.private_key);
    const auto provider_signature = sign_vector(key.get(), vector);
    const auto native_signature = native_sign(vector.private_key, vector.message,
                                              vector.context, vector.randomness);
    check(provider_signature == native_signature, "deterministic signatures differ at the context limit");
    VerificationVector verification{
        vector.id, true, vector.public_key, vector.message, vector.context, provider_signature};
    check(native_verify(verification), "mldsa-native rejected OpenSSL's 255-byte context signature");
    verification.signature = native_signature;
    check(openssl_verify(verification), "OpenSSL rejected mldsa-native's 255-byte context signature");
    verification.context.push_back(0xff);
    check(!native_verify(verification), "mldsa-native accepted a 256-byte context");
}

void production_interoperability(const KeygenVector& vector) {
    auto production_key = KeyPair::generate();
    const auto production_public = production_key.public_key();
    const auto context = application_context();
    const Bytes randomness(32, 0x5a);
    for (const std::size_t size : {0U, 1U, 2U, 127U, 128U, 129U, 255U, 256U, 1024U, 4096U, 32768U}) {
        Bytes message(size);
        for (std::size_t i = 0; i < size; ++i) message[i] = static_cast<Byte>((i * 73 + size) & 255);
        const auto production_signature = production_key.sign(message);
        check(native_verify({0, true, production_public, message, context, production_signature}),
              "production KeyPair signature rejected by independent implementation");
        const auto independent_signature = native_sign(vector.private_key, message, context, randomness);
        check(verify_signature(vector.public_key, independent_signature, message),
              "independent signature rejected by production verifier");

        auto modified_message = message;
        modified_message.push_back(0);
        check(!native_verify({0, false, production_public, modified_message, context, production_signature}),
              "independent verifier accepted a modified production message");
        check(!verify_signature(vector.public_key, independent_signature, modified_message),
              "production verifier accepted a modified independent message");
        check(!native_verify({0, false, production_public, message, {}, production_signature}),
              "production signature verified under empty context");
        const auto empty_context_signature = native_sign(vector.private_key, message, {}, randomness);
        check(!verify_signature(vector.public_key, empty_context_signature, message),
              "production verifier accepted an independent empty-context signature");
        const Bytes wrong_context{'C','u','p','i','d','C','o','i','n',0,'v','1'};
        check(!native_verify({0, false, production_public, message, wrong_context, production_signature}),
              "production signature verified under a different context");
        const auto wrong_context_signature = native_sign(vector.private_key, message, wrong_context, randomness);
        check(!verify_signature(vector.public_key, wrong_context_signature, message),
              "production verifier accepted an independent wrong-context signature");
        auto tampered = independent_signature;
        tampered[0] ^= 1;
        check(!verify_signature(vector.public_key, tampered, message),
              "production verifier accepted a modified independent challenge");
        tampered = independent_signature;
        tampered.back() = 255;
        check(!verify_signature(vector.public_key, tampered, message),
              "production verifier accepted an invalid independent hint count");
        tampered = independent_signature;
        tampered.push_back(0);
        check(!verify_signature(vector.public_key, tampered, message),
              "production verifier accepted an appended independent signature");
    }
}

template <typename Action>
void rejects(Action action, const char* message) {
    ++checks;
    try { action(); }
    catch (const Error&) { return; }
    throw Error(message);
}

void derived_seed_interoperability() {
    // The root and paths are public fixtures. The oracle computes the expected
    // owner before calling the checked production seed import.
    std::array<Byte, REGTEST_WALLET_ROOT_BYTES> bytes{};
    for (std::size_t i = 0; i < bytes.size(); ++i) bytes[i] = static_cast<Byte>(i);
    const RegtestWalletRoot root(bytes);
    const Bytes message{'d','e','r','i','v','e','d',0,0xff};
    Hash previous_owner{};
    for (const auto purpose : {WalletPurpose::receive, WalletPurpose::change}) {
        const auto seed = root.derive(7, purpose, 13);
        Bytes public_key(PUBLIC_KEY_BYTES), private_key(PRIVATE_KEY_BYTES);
        check(cupid_test_mldsa65_keypair_internal(public_key.data(), private_key.data(), seed.bytes().data()) == 0,
              "independent derived key expansion failed");
        const auto owner = key_commitment(public_key);
        check(owner != previous_owner, "derived wallet purposes share an owner");
        previous_owner = owner;
        const auto recovered = KeyPair::from_seed(seed, owner);
        check(recovered.public_key() == public_key, "derived seed recovers a different public key");
        const auto retained = recovered.recovery_seed();
        check(retained && std::equal(retained->bytes().begin(), retained->bytes().end(), seed.bytes().begin()),
              "derived seed export differs");
        check(native_verify({0, true, public_key, message, application_context(), recovered.sign(message)}),
              "independent verifier rejected a derived-key signature");
        auto wrong_owner = owner;
        wrong_owner.front() ^= 1;
        rejects([&] { (void)KeyPair::from_seed(seed, wrong_owner); }, "derived seed accepted a wrong owner");
    }
}

void transaction_interoperability(const KeygenVector& vector) {
    const auto owner = key_commitment(vector.public_key);
    const OutPoint previous{tagged_hash("CupidCoin/test/interop", Bytes{1, 2, 3}), 7};
    const TxOutput prevout{10 * COIN, ML_DSA_65, owner};
    Transaction transaction;
    transaction.inputs.push_back({previous, 0xffffffffU, vector.public_key, {}});
    transaction.outputs.push_back({9 * COIN, ML_DSA_65, owner});
    const auto message = signing_message(transaction, 0, {prevout});
    const auto signature = native_sign(vector.private_key, message, application_context(), Bytes(32, 0));
    transaction.inputs.front().signature = signature;
    Ledger ledger;
    ledger.coins.emplace(previous, Coin{prevout, 1, false});
    check(check_transaction(transaction, ledger, 2, ConsensusParams{}) == COIN,
          "consensus rejected a transaction signed by the independent implementation");
    const auto original = transaction;
    transaction.outputs.front().amount -= 1;
    rejects([&] { check_transaction(transaction, ledger, 2, ConsensusParams{}); },
            "consensus accepted changed outputs on an independently signed transaction");
    transaction = original;
    transaction.network ^= 1;
    ConsensusParams other_network;
    other_network.network = transaction.network;
    rejects([&] { check_transaction(transaction, ledger, 2, other_network); },
            "consensus accepted an independently signed transaction on another network");
    transaction = original;
    ledger.coins.at(previous).output.amount -= 1;
    rejects([&] { check_transaction(transaction, ledger, 2, ConsensusParams{}); },
            "consensus accepted changed previous-output amounts with an independent signature");

    constexpr std::size_t omega = 55, polynomials = 6;
    constexpr auto hints = SIGNATURE_BYTES - omega - polynomials;
    const auto used = signature.back();
    check(used < omega, "independent padding fixture has no unused hint byte");
    auto noncanonical = signature;
    noncanonical[hints + used] = 1;
    check(!verify_signature(vector.public_key, noncanonical, message),
          "production verifier accepted nonzero unused hint padding");
    check(!native_verify({0, false, vector.public_key, message, application_context(), noncanonical}),
          "independent verifier accepted nonzero unused hint padding");
}
} // namespace

int main(int argc, char** argv) {
    try {
        if (argc != 2) throw cupid::Error("usage: mldsa_interop_tests FIXTURE");
        cupid::require_crypto();
        const auto vectors = mldsa_test::load_vectors(argv[1]);
        native_known_answers(vectors);
        context_boundary_interoperability(vectors.keygen.front());
        production_interoperability(vectors.keygen.front());
        derived_seed_interoperability();
        transaction_interoperability(vectors.keygen.front());
        std::cout << "ML-DSA-65 independent tests: 70 NIST and 210 Wycheproof cases, "
                     "25 production seed imports, two derived-key imports, 11 bidirectional message lengths, "
                     "context boundary and consensus transcript; "
                  << mldsa_test::checks << " checks passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "ML-DSA-65 independent tests failed: " << error.what() << '\n';
        return 1;
    }
}
