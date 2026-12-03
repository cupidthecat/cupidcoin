// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "cupid/wallet_derivation.hpp"

#include <openssl/core_names.h>
#include <openssl/crypto.h>
#include <openssl/err.h>
#include <openssl/kdf.h>
#include <openssl/params.h>
#include <algorithm>
#include <memory>

namespace cupid {
namespace {
constexpr char salt[] = "CupidCoin/regtest-wallet-root/v1";

struct ChildSeed {
    std::array<Byte, MLDSA_SEED_BYTES> bytes{};
    ~ChildSeed() { OPENSSL_cleanse(bytes.data(), bytes.size()); }
};

void put_le(std::span<Byte> output, std::uint32_t value) {
    for (auto& byte : output) {
        byte = static_cast<Byte>(value & 0xffU);
        value >>= 8;
    }
}
} // namespace

RegtestWalletRoot::RegtestWalletRoot(std::span<const Byte> root) {
    if (root.size() != root_.size()) throw Error("Regtest wallet root must contain exactly 48 bytes");
    std::copy(root.begin(), root.end(), root_.begin());
}

RegtestWalletRoot::~RegtestWalletRoot() { OPENSSL_cleanse(root_.data(), root_.size()); }

MldsaSeed RegtestWalletRoot::derive(std::uint32_t account, WalletPurpose purpose,
                                  std::uint32_t index) const {
    if (purpose != WalletPurpose::receive && purpose != WalletPurpose::change)
        throw Error("Unknown regtest wallet key purpose");
    // Fixed widths prevent path aliases. The network and scheme are assigned
    // here rather than taken from untrusted caller input.
    std::array<Byte, 15> info{};
    std::span<Byte> fields(info);
    put_le(fields.first(4), REGTEST_NETWORK);
    put_le(fields.subspan(4, 2), ML_DSA_65);
    put_le(fields.subspan(6, 4), account);
    fields[10] = static_cast<Byte>(purpose);
    put_le(fields.subspan(11, 4), index);

    using Kdf = std::unique_ptr<EVP_KDF, decltype(&EVP_KDF_free)>;
    using Context = std::unique_ptr<EVP_KDF_CTX, decltype(&EVP_KDF_CTX_free)>;
    Kdf algorithm(EVP_KDF_fetch(nullptr, "HKDF", nullptr), EVP_KDF_free);
    Context context(algorithm ? EVP_KDF_CTX_new(algorithm.get()) : nullptr, EVP_KDF_CTX_free);
    char digest[] = "SHA384";
    int mode = EVP_KDF_HKDF_MODE_EXTRACT_AND_EXPAND;
    OSSL_PARAM parameters[] = {
        OSSL_PARAM_construct_utf8_string(OSSL_KDF_PARAM_DIGEST, digest, 0),
        OSSL_PARAM_construct_int(OSSL_KDF_PARAM_MODE, &mode),
        OSSL_PARAM_construct_octet_string(OSSL_KDF_PARAM_KEY, const_cast<Byte*>(root_.data()), root_.size()),
        OSSL_PARAM_construct_octet_string(OSSL_KDF_PARAM_SALT, const_cast<char*>(salt), sizeof(salt) - 1),
        OSSL_PARAM_construct_octet_string(OSSL_KDF_PARAM_INFO, info.data(), info.size()),
        OSSL_PARAM_construct_end()
    };
    ChildSeed child;
    if (!context || EVP_KDF_derive(context.get(), child.bytes.data(), child.bytes.size(), parameters) != 1) {
        ERR_clear_error();
        throw Error("Cannot derive regtest wallet key seed");
    }
    return MldsaSeed(child.bytes);
}
} // namespace cupid
