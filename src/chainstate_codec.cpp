// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "chainstate_codec.hpp"
#include "cupid/crypto.hpp"
#include <algorithm>
#include <limits>
#include <type_traits>

namespace cupid::chainstate_codec {
namespace {
template<class T> void put(Bytes& bytes, T value) {
    static_assert(std::is_unsigned_v<T>);
    for (std::size_t i = 0; i < sizeof(T); ++i)
        bytes.push_back(static_cast<Byte>(value >> (i * 8)));
}
void append(Bytes& bytes, std::span<const Byte> value) {
    bytes.insert(bytes.end(), value.begin(), value.end());
}
class Reader {
public:
    explicit Reader(std::span<const Byte> bytes) : bytes_(bytes) {}
    std::span<const Byte> take(std::size_t size) {
        if (size > bytes_.size()) throw Error("truncated chainstate encoding");
        const auto part = bytes_.first(size);
        bytes_ = bytes_.subspan(size);
        return part;
    }
    template<class T> T integer() {
        static_assert(std::is_unsigned_v<T>);
        const auto part = take(sizeof(T));
        std::uint64_t value = 0;
        for (std::size_t i = 0; i < sizeof(T); ++i)
            value |= static_cast<std::uint64_t>(part[i]) << (i * 8);
        return static_cast<T>(value);
    }
    Hash hash() {
        Hash value{};
        const auto part = take(value.size());
        std::copy(part.begin(), part.end(), value.begin());
        return value;
    }
    std::size_t count(std::size_t maximum, std::size_t item_bytes) {
        const auto size = integer<std::uint32_t>();
        if (size > maximum || size > bytes_.size() / item_bytes)
            throw Error("chainstate item count exceeds bounds");
        return size;
    }
    void finish() const {
        if (!bytes_.empty()) throw Error("trailing chainstate bytes");
    }
private:
    std::span<const Byte> bytes_;
};
void append_coins(Bytes& bytes, const Utxos& values) {
    if (values.size() > MAX_BLOCK_BYTES / 58)
        throw Error("chainstate coin count exceeds block bound");
    put(bytes, static_cast<std::uint32_t>(values.size()));
    for (const auto& [point, value] : values) {
        append(bytes, outpoint(point));
        append(bytes, coin(value));
    }
}
Utxos read_coins(Reader& reader) {
    Utxos values;
    const auto count = reader.count(MAX_BLOCK_BYTES / 58, 119);
    for (std::size_t i = 0; i < count; ++i) {
        const auto point = outpoint(reader.take(52));
        const auto value = coin(reader.take(67));
        if (!values.emplace(point, value).second) throw Error("duplicate chainstate coin");
    }
    return values;
}
}

Bytes parameters(const ConsensusParams& params) {
    Bytes bytes;
    // Bump this cache revision when validation semantics change. A mismatch
    // requires an explicit migration; cached validation cannot cross rule sets.
    put(bytes, params.asert ? std::uint32_t{2} : std::uint32_t{1});
    put(bytes, params.network);
    put(bytes, params.pow_limit_bits);
    put(bytes, params.target_spacing);
    put(bytes, params.retarget_interval);
    put(bytes, params.halving_interval);
    put(bytes, params.coinbase_maturity);
    put(bytes, params.genesis_timestamp);
    put(bytes, params.max_future_seconds);
    put(bytes, static_cast<std::uint8_t>(params.no_retarget));
    put(bytes, MAX_MONEY);
    put(bytes, COIN);
    put(bytes, ML_DSA_65);
    for (const auto value : {PUBLIC_KEY_BYTES, SIGNATURE_BYTES, MAX_TX_BYTES,
                            MAX_BLOCK_BYTES, MAX_INPUTS, MAX_OUTPUTS,
                            MAX_BLOCK_TXS, MAX_BLOCK_SIGNATURES})
        put(bytes, static_cast<std::uint64_t>(value));
    if (params.asert) {
        put(bytes, params.asert->half_life);
        put(bytes, params.asert->initial_bits);
    }
    return bytes;
}

Bytes outpoint(const OutPoint& point) {
    Bytes bytes(point.txid.begin(), point.txid.end());
    put(bytes, point.index);
    return bytes;
}
OutPoint outpoint(std::span<const Byte> bytes) {
    Reader reader(bytes);
    OutPoint point{reader.hash(), reader.integer<std::uint32_t>()};
    if (point.index >= MAX_OUTPUTS) throw Error("invalid chainstate output index");
    reader.finish();
    return point;
}
Bytes coin(const Coin& value) {
    Bytes bytes;
    put(bytes, value.output.amount);
    put(bytes, value.output.scheme);
    append(bytes, value.output.owner);
    put(bytes, value.height);
    put(bytes, static_cast<std::uint8_t>(value.coinbase));
    return bytes;
}
Coin coin(std::span<const Byte> bytes) {
    Reader reader(bytes);
    Coin value;
    value.output.amount = reader.integer<Amount>();
    value.output.scheme = reader.integer<std::uint16_t>();
    value.output.owner = reader.hash();
    value.height = reader.integer<std::uint64_t>();
    const auto coinbase = reader.integer<std::uint8_t>();
    if (value.output.amount == 0 || value.output.amount > MAX_MONEY ||
        value.output.scheme != ML_DSA_65 || is_zero(value.output.owner) ||
        coinbase > 1)
        throw Error("invalid chainstate coin");
    value.coinbase = coinbase != 0;
    reader.finish();
    return value;
}
Bytes delta(const LedgerDelta& value) {
    Bytes bytes;
    put(bytes, std::uint32_t{1});
    append_coins(bytes, value.spent);
    append_coins(bytes, value.created);
    if (value.transaction_ids.size() > MAX_BLOCK_TXS)
        throw Error("chainstate transaction count exceeds block bound");
    put(bytes, static_cast<std::uint32_t>(value.transaction_ids.size()));
    for (const auto& id : value.transaction_ids) append(bytes, id);
    if (bytes.size() > MAX_DELTA_BYTES) throw Error("chainstate delta exceeds byte limit");
    return bytes;
}
LedgerDelta delta(std::span<const Byte> bytes) {
    if (bytes.size() > MAX_DELTA_BYTES) throw Error("chainstate delta exceeds byte limit");
    Reader reader(bytes);
    if (reader.integer<std::uint32_t>() != 1) throw Error("unsupported chainstate delta version");
    LedgerDelta value;
    value.spent = read_coins(reader);
    value.created = read_coins(reader);
    const auto count = reader.count(MAX_BLOCK_TXS, Hash{}.size());
    for (std::size_t i = 0; i < count; ++i)
        if (!value.transaction_ids.insert(reader.hash()).second)
            throw Error("duplicate chainstate transaction identifier");
    reader.finish();
    if (delta(value) != Bytes(bytes.begin(), bytes.end()))
        throw Error("noncanonical chainstate delta");
    return value;
}
Hash state_hash(const Hash& id, const Work& work, std::span<const Byte> delta_bytes) {
    Bytes bytes(id.begin(), id.end());
    append(bytes, work);
    append(bytes, delta_bytes);
    return tagged_hash("CupidCoin/chainstate-record/v1", bytes);
}
Hash coin_hash(std::span<const Byte> point, std::span<const Byte> value) {
    Bytes bytes(point.begin(), point.end());
    append(bytes, value);
    return tagged_hash("CupidCoin/chainstate-coin/v1", bytes);
}
} // namespace cupid::chainstate_codec
