// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "mldsa_vectors.hpp"
#include <openssl/core_names.h>
#include <openssl/err.h>
#include <openssl/params.h>
#include <algorithm>
#include <array>
#include <fstream>
#include <set>

namespace mldsa_test {
namespace {
using Context = std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)>;
using Algorithm = std::unique_ptr<EVP_SIGNATURE, decltype(&EVP_SIGNATURE_free)>;
constexpr std::string_view FIXTURE_SHA256 =
    "b900bd37473ed14a3d025d0f9734e91de967a1c95b7cee77ab3b2ac0aea80068";

class Reader {
public:
    explicit Reader(std::span<const Byte> bytes) : remaining_(bytes) {}
    Bytes take(std::size_t count) {
        if (count > remaining_.size()) throw Error("truncated ML-DSA fixture");
        const auto value = remaining_.first(count);
        remaining_ = remaining_.subspan(count);
        return {value.begin(), value.end()};
    }
    std::uint32_t integer() {
        const auto value = take(4);
        std::uint32_t result = 0;
        for (unsigned i = 0; i < 4; ++i) result |= std::uint32_t{value[i]} << (8 * i);
        return result;
    }
    bool boolean() {
        const auto value = take(1).front();
        if (value > 1) throw Error("invalid ML-DSA fixture boolean");
        return value == 1;
    }
    Bytes blob() {
        const auto size = integer();
        if (size > 1024 * 1024) throw Error("ML-DSA fixture field exceeds its size limit");
        return take(size);
    }
    void finish() const {
        if (!remaining_.empty()) throw Error("trailing ML-DSA fixture bytes");
    }
private:
    std::span<const Byte> remaining_;
};

std::vector<VerificationVector> verification_vectors(Reader& reader, std::size_t count) {
    std::vector<VerificationVector> result;
    std::set<std::uint32_t> identifiers;
    for (std::size_t i = 0; i < count; ++i) {
        VerificationVector value;
        value.id = reader.integer();
        if (!identifiers.insert(value.id).second) throw Error("duplicate ML-DSA fixture case");
        value.valid = reader.boolean();
        value.public_key = reader.blob();
        value.message = reader.blob();
        value.context = reader.blob();
        value.signature = reader.blob();
        result.push_back(std::move(value));
    }
    return result;
}

const Byte* message_data(std::span<const Byte> message) {
    static constexpr Byte empty = 0;
    return message.empty() ? &empty : message.data();
}
} // namespace

void check(bool condition, const std::string& message) {
    ++checks;
    if (!condition) {
        const auto* reason = ERR_reason_error_string(ERR_peek_last_error());
        throw Error(message + (reason ? std::string(": ") + reason : ""));
    }
}

std::string case_name(const char* suite, std::uint32_t id) {
    return std::string(suite) + " case " + std::to_string(id);
}

Vectors load_vectors(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary | std::ios::ate);
    if (!input) throw Error("cannot open ML-DSA fixtures");
    const auto size = input.tellg();
    if (size < 24 || size > 8 * 1024 * 1024) throw Error("invalid ML-DSA fixture size");
    Bytes data(static_cast<std::size_t>(size));
    input.seekg(0);
    input.read(reinterpret_cast<char*>(data.data()), static_cast<std::streamsize>(data.size()));
    if (!input) throw Error("cannot finish reading ML-DSA fixtures");
    std::array<Byte, 32> digest{};
    std::size_t digest_size = 0;
    check(EVP_Q_digest(nullptr, "SHA256", nullptr, data.data(), data.size(), digest.data(),
                       &digest_size) == 1 && digest_size == digest.size(),
          "cannot hash ML-DSA fixtures");
    check(hex(digest) == FIXTURE_SHA256, "ML-DSA fixture checksum mismatch");
    Reader reader(data);
    check(reader.take(8) == Bytes({'C','U','P','M','L','D','S','1'}), "ML-DSA fixture magic");
    const std::array<std::uint32_t, 4> counts{
        reader.integer(), reader.integer(), reader.integer(), reader.integer()};
    check(counts == std::array<std::uint32_t, 4>{25, 30, 15, 210}, "ML-DSA fixture case counts");
    Vectors result;
    std::set<std::uint32_t> keygen_ids, signing_ids;
    for (std::uint32_t i = 0; i < counts[0]; ++i) {
        KeygenVector value;
        value.id = reader.integer();
        if (!keygen_ids.insert(value.id).second) throw Error("duplicate ML-DSA keygen case");
        value.seed = reader.take(32);
        value.public_key = reader.take(PUBLIC_KEY_BYTES);
        value.private_key = reader.take(PRIVATE_KEY_BYTES);
        result.keygen.push_back(std::move(value));
    }
    for (std::uint32_t i = 0; i < counts[1]; ++i) {
        SigningVector value;
        value.id = reader.integer();
        if (!signing_ids.insert(value.id).second) throw Error("duplicate ML-DSA signing case");
        value.deterministic = reader.boolean();
        value.public_key = reader.take(PUBLIC_KEY_BYTES);
        value.private_key = reader.take(PRIVATE_KEY_BYTES);
        value.message = reader.blob();
        value.context = reader.blob();
        if (value.context.size() > MAX_CONTEXT_BYTES) throw Error("invalid NIST signing context length");
        value.randomness = reader.take(32);
        value.signature = reader.take(SIGNATURE_BYTES);
        result.signing.push_back(std::move(value));
    }
    result.verification = verification_vectors(reader, counts[2]);
    result.wycheproof = verification_vectors(reader, counts[3]);
    reader.finish();
    return result;
}

Pkey generate_seeded_key(std::span<const Byte> seed) {
    check(seed.size() == 32, "invalid known-answer seed length");
    Context context(EVP_PKEY_CTX_new_from_name(nullptr, "ML-DSA-65", nullptr), EVP_PKEY_CTX_free);
    OSSL_PARAM parameters[] = {
        OSSL_PARAM_construct_octet_string(OSSL_PKEY_PARAM_ML_DSA_SEED,
                                         const_cast<Byte*>(seed.data()), seed.size()),
        OSSL_PARAM_construct_end()
    };
    check(context && EVP_PKEY_keygen_init(context.get()) == 1 &&
          EVP_PKEY_CTX_set_params(context.get(), parameters) == 1, "seeded keygen initialization");
    EVP_PKEY* raw = nullptr;
    const auto generated = EVP_PKEY_generate(context.get(), &raw);
    Pkey key(raw, EVP_PKEY_free);
    check(generated == 1 && key, "seeded keygen failed");
    return key;
}

Pkey import_private_key(std::span<const Byte> public_key, std::span<const Byte> private_key) {
    Context context(EVP_PKEY_CTX_new_from_name(nullptr, "ML-DSA-65", nullptr), EVP_PKEY_CTX_free);
    check(context && EVP_PKEY_fromdata_init(context.get()) == 1, "known-answer key import setup");
    OSSL_PARAM parameters[] = {
        OSSL_PARAM_construct_octet_string(OSSL_PKEY_PARAM_PUB_KEY,
                                         const_cast<Byte*>(public_key.data()), public_key.size()),
        OSSL_PARAM_construct_octet_string(OSSL_PKEY_PARAM_PRIV_KEY,
                                         const_cast<Byte*>(private_key.data()), private_key.size()),
        OSSL_PARAM_construct_end()
    };
    EVP_PKEY* raw = nullptr;
    const auto imported = EVP_PKEY_fromdata(context.get(), &raw, EVP_PKEY_KEYPAIR, parameters);
    Pkey key(raw, EVP_PKEY_free);
    check(imported == 1 && key, "known-answer private key import failed");
    return key;
}

Bytes export_key(EVP_PKEY* key, const char* name, std::size_t size) {
    Bytes result(size);
    std::size_t actual = 0;
    check(EVP_PKEY_get_octet_string_param(key, name, result.data(), result.size(), &actual) == 1 &&
          actual == size, "known-answer key export failed");
    return result;
}

Bytes sign_vector(EVP_PKEY* key, const SigningVector& vector) {
    Context context(EVP_PKEY_CTX_new_from_pkey(nullptr, key, nullptr), EVP_PKEY_CTX_free);
    Algorithm algorithm(EVP_SIGNATURE_fetch(nullptr, "ML-DSA-65", nullptr), EVP_SIGNATURE_free);
    int deterministic = vector.deterministic ? 1 : 0;
    std::array<OSSL_PARAM, 4> parameters{
        OSSL_PARAM_construct_octet_string(OSSL_SIGNATURE_PARAM_CONTEXT_STRING,
            const_cast<Byte*>(message_data(vector.context)), vector.context.size()),
        OSSL_PARAM_construct_int(OSSL_SIGNATURE_PARAM_DETERMINISTIC, &deterministic),
        OSSL_PARAM_construct_end(), OSSL_PARAM_construct_end()
    };
    if (!vector.deterministic) {
        parameters[2] = OSSL_PARAM_construct_octet_string(OSSL_SIGNATURE_PARAM_TEST_ENTROPY,
            const_cast<Byte*>(vector.randomness.data()), vector.randomness.size());
    }
    check(context && algorithm &&
          EVP_PKEY_sign_message_init(context.get(), algorithm.get(), parameters.data()) == 1,
          case_name("known-answer signing initialization", vector.id));
    Bytes signature(SIGNATURE_BYTES);
    std::size_t size = signature.size();
    check(EVP_PKEY_sign(context.get(), signature.data(), &size,
                       message_data(vector.message), vector.message.size()) == 1 && size == signature.size(),
          "known-answer signing failed");
    return signature;
}

SigningVector context_boundary_vector(const KeygenVector& key) {
    Bytes context(MAX_CONTEXT_BYTES);
    for (std::size_t i = 0; i < context.size(); ++i)
        context[i] = static_cast<Byte>(i);
    return {key.id, true, key.public_key, key.private_key, {'c', 't', 'x', 0, 0xff},
            std::move(context), Bytes(32, 0), {}};
}

void check_oversized_signing_context(EVP_PKEY* key, std::span<const Byte> bytes) {
    check(bytes.size() > MAX_CONTEXT_BYTES, "oversized signing test needs an oversized context");
    Context context(EVP_PKEY_CTX_new_from_pkey(nullptr, key, nullptr), EVP_PKEY_CTX_free);
    Algorithm algorithm(EVP_SIGNATURE_fetch(nullptr, "ML-DSA-65", nullptr), EVP_SIGNATURE_free);
    check(context && algorithm, "oversized signing test setup failed");
    OSSL_PARAM parameters[] = {
        OSSL_PARAM_construct_octet_string(OSSL_SIGNATURE_PARAM_CONTEXT_STRING,
            const_cast<Byte*>(bytes.data()), bytes.size()),
        OSSL_PARAM_construct_end()
    };
    check(EVP_PKEY_sign_message_init(context.get(), algorithm.get(), parameters) == 0,
          "OpenSSL signing initialization must reject an oversized context");
    ERR_clear_error();
}

bool openssl_verify(const VerificationVector& vector) {
    if (vector.public_key.size() != PUBLIC_KEY_BYTES || vector.signature.size() != SIGNATURE_BYTES) return false;
    Context import(EVP_PKEY_CTX_new_from_name(nullptr, "ML-DSA-65", nullptr), EVP_PKEY_CTX_free);
    check(import && EVP_PKEY_fromdata_init(import.get()) == 1, "verification key import setup");
    OSSL_PARAM key_parameters[] = {
        OSSL_PARAM_construct_octet_string(OSSL_PKEY_PARAM_PUB_KEY,
            const_cast<Byte*>(vector.public_key.data()), vector.public_key.size()),
        OSSL_PARAM_construct_end()
    };
    EVP_PKEY* raw = nullptr;
    const auto imported = EVP_PKEY_fromdata(import.get(), &raw, EVP_PKEY_PUBLIC_KEY, key_parameters);
    Pkey key(raw, EVP_PKEY_free);
    check(imported == 1 && key, "verification key import failed");
    Context context(EVP_PKEY_CTX_new_from_pkey(nullptr, key.get(), nullptr), EVP_PKEY_CTX_free);
    Algorithm algorithm(EVP_SIGNATURE_fetch(nullptr, "ML-DSA-65", nullptr), EVP_SIGNATURE_free);
    OSSL_PARAM parameters[] = {
        OSSL_PARAM_construct_octet_string(OSSL_SIGNATURE_PARAM_CONTEXT_STRING,
            const_cast<Byte*>(message_data(vector.context)), vector.context.size()),
        OSSL_PARAM_construct_end()
    };
    check(context && algorithm, case_name("known-answer verification setup", vector.id));
    const auto initialized = EVP_PKEY_verify_message_init(context.get(), algorithm.get(), parameters);
    if (vector.context.size() > MAX_CONTEXT_BYTES) {
        check(initialized == 0, case_name("OpenSSL verification must reject an oversized context", vector.id));
        ERR_clear_error();
        return false;
    }
    check(initialized == 1, case_name("known-answer verification initialization", vector.id));
    const auto result = EVP_PKEY_verify(context.get(), vector.signature.data(), vector.signature.size(),
                                       message_data(vector.message), vector.message.size());
    ERR_clear_error();
    return result == 1;
}
} // namespace mldsa_test
