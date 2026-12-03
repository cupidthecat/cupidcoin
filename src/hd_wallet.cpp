// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "cupid/hd_wallet.hpp"
#include "hd_wallet_envelope.hpp"
#include "wallet_file.hpp"
#include <openssl/crypto.h>
#include <openssl/rand.h>
#include <algorithm>
#include <utility>

namespace cupid {
namespace {
using namespace hd_wallet_envelope;
constexpr std::size_t receive_offset = REGTEST_WALLET_ROOT_BYTES;
constexpr std::size_t change_offset = receive_offset + 4;

struct Payload {
    std::array<Byte, payload_bytes + 1> data{};
    ~Payload() { OPENSSL_cleanse(data.data(), data.size()); }
    Payload() = default;
    Payload(const Payload&) = delete;
    Payload& operator=(const Payload&) = delete;
    auto bytes() const { return std::span<const Byte, payload_bytes + 1>(data).first<payload_bytes>(); }
    auto root() const { return bytes().first<REGTEST_WALLET_ROOT_BYTES>(); }
};

std::uint32_t read_count(const Payload& payload, std::size_t offset) {
    std::uint32_t result = 0;
    for (unsigned int i = 0; i < 4; ++i)
        result |= static_cast<std::uint32_t>(payload.data[offset + i]) << (8 * i);
    return result;
}

void write_count(Payload& payload, std::size_t offset, std::uint32_t count) {
    for (unsigned int i = 0; i < 4; ++i)
        payload.data[offset + i] = static_cast<Byte>(count >> (8 * i));
}

void validate(HdWalletState state) {
    if (state.receive_count > MAX_HD_WALLET_COUNT || state.change_count > MAX_HD_WALLET_COUNT)
        throw Error("Deterministic wallet issuance count exceeds the supported limit");
}

HdWalletState state_of(const Payload& payload) {
    HdWalletState state{read_count(payload, receive_offset), read_count(payload, change_offset)};
    validate(state);
    return state;
}

void set_state(Payload& payload, HdWalletState state) {
    validate(state);
    write_count(payload, receive_offset, state.receive_count);
    write_count(payload, change_offset, state.change_count);
}

std::size_t offset_for(WalletPurpose purpose) {
    switch (purpose) {
    case WalletPurpose::receive: return receive_offset;
    case WalletPurpose::change: return change_offset;
    }
    throw Error("Invalid deterministic wallet address purpose");
}

std::filesystem::path directory(const std::filesystem::path& file) {
#ifndef __linux__
    throw Error("Deterministic wallet operations require validated Linux publication");
#endif
    const auto name = file.filename().string();
    if (name.empty() || name == "." || name == ".." ||
        name == ".wallet.lock" || name.starts_with(".cupid-wallet-"))
        throw Error("Invalid deterministic wallet filename");
    return file.parent_path().empty() ? std::filesystem::path(".") : file.parent_path();
}

Bytes read_ciphertext(const std::filesystem::path& file) {
    Bytes bytes(file_bytes + 1);
    const auto size = wallet_file::read_private(file, bytes, file_bytes);
    if (size != file_bytes) throw Error("Invalid deterministic wallet file size");
    bytes.resize(size);
    return bytes;
}

Bytes unlock(const std::filesystem::path& file, std::span<const Byte> passphrase, Payload& payload) {
    auto original = read_ciphertext(file);
    hd_wallet_envelope::open(original, passphrase, payload.data);
    (void)state_of(payload);
    return original;
}

Bytes seal_checked(const Payload& payload, std::span<const Byte> passphrase) {
    auto ciphertext = seal(payload.bytes(), passphrase);
    Payload verified;
    hd_wallet_envelope::open(ciphertext, passphrase, verified.data);
    if (CRYPTO_memcmp(payload.data.data(), verified.data.data(), payload_bytes) != 0)
        throw Error("Deterministic wallet encryption did not reproduce its payload");
    return ciphertext;
}

void publish_new(const std::filesystem::path& file, std::span<const Byte> passphrase,
                 const Payload& payload) {
    auto ciphertext = seal_checked(payload, passphrase);
    wallet_file::Lock lock(directory(file));
    wallet_file::write_private(file, ciphertext);
    try {
        if (read_ciphertext(file) != ciphertext)
            throw Error("Published bytes differ from verified ciphertext");
    } catch (const std::exception& error) {
        throw Error(std::string("Deterministic wallet was published but verification failed; preserve the file: ") +
                    error.what());
    }
}

void replace(const std::filesystem::path& file, std::span<const Byte> passphrase,
             const Payload& payload, std::span<const Byte> original) {
    wallet_file::replace_private(file, original, seal_checked(payload, passphrase));
}

KeyPair derive(const RegtestWalletRoot& root, WalletPurpose purpose, std::uint32_t index) {
    return KeyPair::derive_from_seed(root.derive(0, purpose, index));
}

HdWalletSpendSession derive_spend_session(const Payload& payload, HdWalletState state,
                                          std::uint32_t change_index) {
    if (state.receive_count + state.change_count > MAX_HD_SPEND_OWNERS || change_index >= state.change_count)
        throw Error("Invalid deterministic spend session or unissued change index");
    const RegtestWalletRoot root(payload.root());
    std::vector<HdWalletSpendKey> keys;
    keys.reserve(state.receive_count + state.change_count);
    std::set<Hash> owners;
    const auto append = [&](WalletPurpose purpose, std::uint32_t count) {
        for (std::uint32_t index = 0; index < count; ++index) {
            auto key = derive(root, purpose, index);
            const auto owner = key.owner();
            if (!owners.insert(owner).second)
                throw Error("Deterministic wallet spend session has duplicate owner commitments");
            keys.push_back({{purpose, index, owner}, std::move(key)});
        }
    };
    append(WalletPurpose::receive, state.receive_count);
    append(WalletPurpose::change, state.change_count);
    const auto change = keys[state.receive_count + change_index].address;
    return {std::move(keys), change};
}

std::vector<HdWalletAddress> owners(const std::filesystem::path& file,
    std::span<const Byte> passphrase, WalletPurpose purpose, std::uint32_t start,
    std::uint32_t count, bool recovery) {
    const auto offset = offset_for(purpose);
    if (count > MAX_HD_EXPORT_PAGE || start > MAX_HD_WALLET_COUNT ||
        count > MAX_HD_WALLET_COUNT - start)
        throw Error("Invalid deterministic wallet owner export range");
    Payload payload;
    {
        wallet_file::Lock lock(directory(file));
        (void)unlock(file, passphrase, payload);
    }
    const auto limit = recovery ? MAX_HD_WALLET_COUNT : read_count(payload, offset);
    if (start > limit || count > limit - start)
        throw Error("Owner export range exceeds issued addresses");
    const RegtestWalletRoot root(payload.root());
    std::vector<HdWalletAddress> result;
    result.reserve(count);
    for (std::uint32_t index = start; index < start + count; ++index)
        result.push_back({purpose, index, derive(root, purpose, index).owner()});
    return result;
}
} // namespace

void RegtestHdWallet::create(const std::filesystem::path& file, std::span<const Byte> passphrase) {
    Payload payload;
    if (RAND_priv_bytes(payload.data.data(), static_cast<int>(REGTEST_WALLET_ROOT_BYTES)) != 1)
        throw Error("Cannot generate deterministic wallet root");
    publish_new(file, passphrase, payload);
}

void RegtestHdWallet::recover(const std::filesystem::path& file, std::span<const Byte> passphrase,
                              std::span<const Byte> root, HdWalletState state) {
    if (root.size() != REGTEST_WALLET_ROOT_BYTES)
        throw Error("Deterministic wallet root must contain exactly 48 bytes");
    Payload payload;
    std::copy(root.begin(), root.end(), payload.data.begin());
    set_state(payload, state);
    publish_new(file, passphrase, payload);
}

HdWalletState RegtestHdWallet::load(const std::filesystem::path& file, std::span<const Byte> passphrase) {
    wallet_file::Lock lock(directory(file));
    Payload payload;
    (void)unlock(file, passphrase, payload);
    return state_of(payload);
}

HdWalletAddress RegtestHdWallet::issue(const std::filesystem::path& file,
                                       std::span<const Byte> passphrase, WalletPurpose purpose) {
    const auto offset = offset_for(purpose);
    wallet_file::Lock lock(directory(file));
    Payload payload;
    const auto original = unlock(file, passphrase, payload);
    const auto index = read_count(payload, offset);
    if (index == MAX_HD_WALLET_COUNT)
        throw Error("Deterministic wallet address issuance exhausted");
    const RegtestWalletRoot root(payload.root());
    const HdWalletAddress address{purpose, index, derive(root, purpose, index).owner()};
    write_count(payload, offset, index + 1);
    replace(file, passphrase, payload, original);
    return address;
}

KeyPair RegtestHdWallet::key(const std::filesystem::path& file, std::span<const Byte> passphrase,
                            WalletPurpose purpose, std::uint32_t index) {
    const auto offset = offset_for(purpose);
    Payload payload;
    {
        wallet_file::Lock lock(directory(file));
        (void)unlock(file, passphrase, payload);
    }
    if (index >= read_count(payload, offset)) throw Error("Deterministic wallet address was not issued");
    const RegtestWalletRoot root(payload.root());
    return derive(root, purpose, index);
}

HdWalletSpendSession RegtestHdWallet::begin_spend(const std::filesystem::path& file,
                                                  std::span<const Byte> passphrase) {
    wallet_file::Lock lock(directory(file));
    Payload payload;
    const auto original = unlock(file, passphrase, payload);
    const auto state = state_of(payload);
    // Both authenticated counters have already been bounded by state_of.
    const auto issued = state.receive_count + state.change_count;
    if (issued >= MAX_HD_SPEND_OWNERS)
        throw Error("Deterministic wallet spend session exceeds the 256-owner limit including fresh change");

    auto session = derive_spend_session(payload, {state.receive_count, state.change_count + 1}, state.change_count);
    write_count(payload, change_offset, state.change_count + 1);
    replace(file, passphrase, payload, original);
    return session;
}

HdWalletSpendSession RegtestHdWallet::resume_spend(const std::filesystem::path& file,
                                                   std::span<const Byte> passphrase, std::uint32_t change_index) {
    Payload payload;
    {
        wallet_file::Lock lock(directory(file));
        (void)unlock(file, passphrase, payload);
    }
    return derive_spend_session(payload, state_of(payload), change_index);
}

std::vector<HdWalletAddress> RegtestHdWallet::export_owners(const std::filesystem::path& file,
    std::span<const Byte> passphrase, WalletPurpose purpose, std::uint32_t start, std::uint32_t count) {
    return owners(file, passphrase, purpose, start, count, false);
}

std::vector<HdWalletAddress> RegtestHdWallet::recovery_owners(const std::filesystem::path& file,
    std::span<const Byte> passphrase, WalletPurpose purpose, std::uint32_t start, std::uint32_t count) {
    return owners(file, passphrase, purpose, start, count, true);
}

void RegtestHdWallet::advance_recovery(const std::filesystem::path& file,
                                      std::span<const Byte> passphrase, HdWalletState state) {
    validate(state);
    wallet_file::Lock lock(directory(file));
    Payload payload;
    const auto original = unlock(file, passphrase, payload);
    const auto prior = state_of(payload);
    if (state.receive_count < prior.receive_count || state.change_count < prior.change_count)
        throw Error("Deterministic wallet issuance counts cannot decrease");
    if (state == prior) return;
    set_state(payload, state);
    replace(file, passphrase, payload, original);
}

void RegtestHdWallet::backup(const std::filesystem::path& source, std::span<const Byte> source_passphrase,
                             const std::filesystem::path& destination,
                             std::span<const Byte> destination_passphrase) {
    Payload payload;
    {
        wallet_file::Lock lock(directory(source));
        (void)unlock(source, source_passphrase, payload);
    }
    publish_new(destination, destination_passphrase, payload);
}

void RegtestHdWallet::restore(const std::filesystem::path& backup_file,
                              std::span<const Byte> backup_passphrase,
                              const std::filesystem::path& destination,
                              std::span<const Byte> destination_passphrase) {
    backup(backup_file, backup_passphrase, destination, destination_passphrase);
}
} // namespace cupid
