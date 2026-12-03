// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once

#include <array>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace cupid {
using Byte = std::uint8_t;
using Bytes = std::vector<Byte>;
using Hash = std::array<Byte, 48>;
using Work = std::array<Byte, 64>;
using Amount = std::uint64_t;
inline constexpr Amount COIN = 100'000'000;
inline constexpr Amount MAX_MONEY = 21'000'000 * COIN;
inline constexpr Amount INITIAL_SUBSIDY = 50 * COIN;
inline constexpr std::uint32_t REGTEST_NETWORK = 0x43555052;
/** Disposable private integration network; not public testnet or mainnet. */
inline constexpr std::uint32_t PRIVATE_TEST_NETWORK = 0x43555049;
inline constexpr std::uint32_t TESTNET_V1_NETWORK = 0x43555054;
/** Only these disposable network identities have implemented wallet profiles. */
constexpr bool supported_test_network(std::uint32_t network) noexcept {
    return network == REGTEST_NETWORK || network == PRIVATE_TEST_NETWORK || network == TESTNET_V1_NETWORK;
}
constexpr bool supports_wallet_issuance_suspension(std::uint32_t network) noexcept {
    return supported_test_network(network) && network != REGTEST_NETWORK;
}
inline constexpr std::uint16_t ML_DSA_65 = 1;
inline constexpr std::size_t PUBLIC_KEY_BYTES = 1952;
inline constexpr std::size_t SIGNATURE_BYTES = 3309;
inline constexpr std::size_t MAX_TX_BYTES = 1'048'576;
inline constexpr std::size_t MAX_BLOCK_BYTES = 4'194'304;
inline constexpr std::size_t MAX_INPUTS = 128;
inline constexpr std::size_t MAX_OUTPUTS = 128;
inline constexpr std::size_t MAX_BLOCK_TXS = 4096;
inline constexpr std::size_t MAX_BLOCK_SIGNATURES = 512;
inline constexpr std::size_t MEDIAN_TIME_WINDOW = 11;

class Error : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

struct OutPoint {
    Hash txid{};
    std::uint32_t index{};
    auto operator<=>(const OutPoint&) const = default;
};

struct TxInput {
    OutPoint previous;
    std::uint32_t sequence = 0xffffffffU;
    Bytes public_key;
    Bytes signature;
};

struct TxOutput {
    Amount amount{};
    std::uint16_t scheme = ML_DSA_65;
    Hash owner{};
    auto operator<=>(const TxOutput&) const = default;
};

struct Transaction {
    std::uint32_t version = 1;
    std::uint32_t network = REGTEST_NETWORK;
    bool coinbase = false;
    std::uint64_t lock_height = 0;
    std::uint64_t coinbase_height = 0;
    std::uint64_t coinbase_nonce = 0;
    std::vector<TxInput> inputs;
    std::vector<TxOutput> outputs;
};

struct BlockHeader {
    std::uint32_t version = 1;
    std::uint32_t network = REGTEST_NETWORK;
    Hash previous{};
    Hash merkle{};
    std::uint64_t timestamp{};
    std::uint32_t bits = 0x300fffffU;
    std::uint64_t height{};
    std::uint64_t nonce{};
};

struct Block {
    BlockHeader header;
    std::vector<Transaction> transactions;
};

struct Coin {
    TxOutput output;
    std::uint64_t height{};
    bool coinbase = false;
    auto operator<=>(const Coin&) const = default;
};
using Utxos = std::map<OutPoint, Coin>;

struct Ledger {
    Utxos coins;
    std::set<Hash> transaction_ids;
    bool operator==(const Ledger&) const = default;
};

struct AsertSchedule {
    // Seconds of schedule error that double or halve the target.
    std::uint64_t half_life{};
    std::uint32_t initial_bits{};
    bool operator==(const AsertSchedule&) const = default;
};

// Defaults are the existing regtest profile. Other parameter sets must be explicit.
struct ConsensusParams {
    std::uint32_t network = REGTEST_NETWORK;
    std::uint32_t pow_limit_bits = 0x300fffffU;
    std::uint64_t target_spacing = 600;
    std::uint64_t retarget_interval = 2016;
    std::uint64_t halving_interval = 150;
    std::uint64_t coinbase_maturity = 100;
    std::uint64_t genesis_timestamp = 1'796'169'600;
    std::uint64_t max_future_seconds = 7200;
    bool no_retarget = true;
    std::optional<AsertSchedule> asert;

    bool operator==(const ConsensusParams&) const = default;

    constexpr bool uses_interval_retarget() const noexcept {
        return !no_retarget && !asert;
    }
};

/** Fixed, deliberately easy private integration profile. No economic or launch
 * parameters are assigned by this fixture. All rewards are disposable.
 */
constexpr ConsensusParams private_test_params() noexcept {
    ConsensusParams params;
    params.network = PRIVATE_TEST_NETWORK;
    ++params.genesis_timestamp;
    return params;
}

/** Versioned, valueless public testnet profile. */
constexpr ConsensusParams testnet_v1_params() noexcept {
    ConsensusParams params;
    params.network = TESTNET_V1_NETWORK;
    params.genesis_timestamp = 1'796'292'000;
    params.pow_limit_bits = 0x2f100000U;
    params.target_spacing = 60;
    params.retarget_interval = 0;
    params.no_retarget = false;
    params.asert = AsertSchedule{3600, 0x2f010000U};
    params.halving_interval = 21'000;
    params.coinbase_maturity = 12;
    params.max_future_seconds = 120;
    return params;
}

constexpr std::optional<ConsensusParams> test_network_params(std::string_view profile) noexcept {
    if (profile == "regtest") return ConsensusParams{};
    if (profile == "private-test") return private_test_params();
    if (profile == "testnet-v1") return testnet_v1_params();
    return std::nullopt;
}

constexpr std::string_view test_network_name(std::uint32_t network) {
    if (network == REGTEST_NETWORK) return "regtest";
    if (network == PRIVATE_TEST_NETWORK) return "private-test";
    if (network == TESTNET_V1_NETWORK) return "testnet-v1";
    throw Error("unsupported test network");
}

std::string hex(std::span<const Byte> bytes);
Bytes unhex(const std::string& text);
Hash hash_from_hex(const std::string& text);
bool is_zero(const Hash& hash);
std::uint64_t unix_time();
} // namespace cupid
