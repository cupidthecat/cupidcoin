// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "cupid/wallet_derivation.hpp"
#include <openssl/crypto.h>
#include <openssl/kdf.h>
#include <algorithm>
#include <iostream>
#include <limits>
#include <type_traits>

using namespace cupid;

#ifdef CUPID_KDF_FAILURE_TESTING
namespace {
bool inject_failure = false;
Byte* failed_output = nullptr;
bool erased_failed_output = false;
}
extern "C" int __real_EVP_KDF_derive(EVP_KDF_CTX*, unsigned char*, std::size_t, const OSSL_PARAM*);
extern "C" int __wrap_EVP_KDF_derive(EVP_KDF_CTX* ctx, unsigned char* out, std::size_t size,
                                    const OSSL_PARAM* parameters) {
    if (inject_failure) {
        std::fill_n(out, size, Byte{0xa5});
        failed_output = out;
        return 0;
    }
    return __real_EVP_KDF_derive(ctx, out, size, parameters);
}
extern "C" void __real_OPENSSL_cleanse(void*, std::size_t);
extern "C" void __wrap_OPENSSL_cleanse(void* pointer, std::size_t size) {
    const bool watching = failed_output != nullptr && pointer == failed_output;
    const auto* bytes = static_cast<const Byte*>(pointer);
    const bool contained_output = watching && size == MLDSA_SEED_BYTES &&
        std::all_of(bytes, bytes + size, [](Byte byte) { return byte == 0xa5; });
    __real_OPENSSL_cleanse(pointer, size);
    if (watching) {
        erased_failed_output = contained_output &&
            std::all_of(bytes, bytes + size, [](Byte byte) { return byte == 0; });
        failed_output = nullptr;
    }
}
#endif

namespace {
static_assert(!std::is_copy_constructible_v<RegtestWalletRoot>);
static_assert(!std::is_copy_assignable_v<RegtestWalletRoot>);
static_assert(!std::is_move_constructible_v<RegtestWalletRoot>);

void check(bool condition, const char* message) {
    if (!condition) throw Error(message);
}

template<class Action>
void rejects(Action action, const char* message) {
    try { action(); }
    catch (const Error&) { return; }
    throw Error(message);
}

void emit_vectors(const RegtestWalletRoot& root) {
    constexpr auto max = std::numeric_limits<std::uint32_t>::max();
    constexpr std::array<std::uint32_t, 6> accounts{0, 1, 255, 256, 0x12345678U, max};
    constexpr std::array<std::uint32_t, 7> indices{0, 1, 255, 256, 65536, 0x87654321U, max};
    for (const auto account : accounts) {
        for (const auto purpose : {WalletPurpose::receive, WalletPurpose::change}) {
            for (const auto index : indices) {
                const auto seed = root.derive(account, purpose, index);
                std::cout << hex(seed.bytes()) << '\n';
            }
        }
    }
}
} // namespace

int main() {
    try {
        std::array<Byte, REGTEST_WALLET_ROOT_BYTES> bytes{};
        for (std::size_t i = 0; i < bytes.size(); ++i) bytes[i] = static_cast<Byte>(i);
        rejects([&] { RegtestWalletRoot root(std::span<const Byte>{}); }, "accepted empty root");
        rejects([&] { RegtestWalletRoot root(std::span<const Byte>(bytes).first(32)); }, "accepted child seed as root");
        rejects([&] { RegtestWalletRoot root(std::span<const Byte>(bytes).first(47)); }, "accepted short root");
        const std::array<Byte, 49> long_root{};
        rejects([&] { RegtestWalletRoot root(long_root); }, "accepted oversized root");
        const RegtestWalletRoot root(bytes);
        rejects([&] { (void)root.derive(0, static_cast<WalletPurpose>(2), 0); }, "accepted unknown purpose");
        rejects([&] { (void)root.derive(0, static_cast<WalletPurpose>(255), 0); }, "accepted unknown purpose");
        const auto before = root.derive(0, WalletPurpose::receive, 0);
#ifdef CUPID_KDF_FAILURE_TESTING
        inject_failure = true;
        rejects([&] { (void)root.derive(0, WalletPurpose::receive, 0); }, "accepted failed KDF output");
        inject_failure = false;
        check(erased_failed_output && failed_output == nullptr, "partial failed KDF output was not erased");
#endif
        const auto after = root.derive(0, WalletPurpose::receive, 0);
        check(std::equal(before.bytes().begin(), before.bytes().end(), after.bytes().begin()), "derive/retry changed key");
        // Mutating the caller's fixture after import must not change the owned root.
        for (std::size_t i = 0; i < bytes.size(); ++i) bytes[i] = static_cast<Byte>(255 - i);
        emit_vectors(root);
        const RegtestWalletRoot second(bytes);
        emit_vectors(second);
        // Length validation cannot distinguish this disposable vector from a random root.
        bytes.fill(0);
        const RegtestWalletRoot zero(bytes);
        emit_vectors(zero);
        rejects([&] { const TestWalletRoot unknown(bytes, 0); }, "accepted unassigned wallet network");
        // Independently checked private-test paths must differ from the
        // original regtest vectors even when the supplied root is the same.
        for (std::size_t i = 0; i < bytes.size(); ++i) bytes[i] = static_cast<Byte>(i);
        const TestWalletRoot private_first(bytes, PRIVATE_TEST_NETWORK);
        emit_vectors(private_first);
        for (std::size_t i = 0; i < bytes.size(); ++i) bytes[i] = static_cast<Byte>(255 - i);
        const TestWalletRoot private_second(bytes, PRIVATE_TEST_NETWORK);
        emit_vectors(private_second);
        bytes.fill(0);
        const TestWalletRoot private_zero(bytes, PRIVATE_TEST_NETWORK);
        emit_vectors(private_zero);
        for (std::size_t i = 0; i < bytes.size(); ++i) bytes[i] = static_cast<Byte>(i);
        const TestWalletRoot testnet_first(bytes, TESTNET_V1_NETWORK);
        emit_vectors(testnet_first);
        for (std::size_t i = 0; i < bytes.size(); ++i) bytes[i] = static_cast<Byte>(255 - i);
        const TestWalletRoot testnet_second(bytes, TESTNET_V1_NETWORK);
        emit_vectors(testnet_second);
        bytes.fill(0);
        const TestWalletRoot testnet_zero(bytes, TESTNET_V1_NETWORK);
        emit_vectors(testnet_zero);
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
