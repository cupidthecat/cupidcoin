// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "cupid/codec.hpp"
#include "cupid/crypto.hpp"

#include <algorithm>
#include <chrono>
#include <limits>
#include <string_view>
#include <type_traits>
#include <utility>

namespace cupid {
namespace {
constexpr std::size_t INPUT_BASE_BYTES = 56;
constexpr std::size_t OUTPUT_BYTES = 58;

class Writer {
public:
    explicit Writer(std::size_t limit) : limit_(limit) {}

    template <typename T> void integer(T value) {
        static_assert(std::is_unsigned_v<T>);
        room(sizeof(T));
        for (std::size_t i = 0; i < sizeof(T); ++i) {
            data_.push_back(static_cast<Byte>(value & 0xffU));
            value = static_cast<T>(value >> 8U);
        }
    }

    void bytes(std::span<const Byte> value) {
        room(value.size());
        data_.insert(data_.end(), value.begin(), value.end());
    }

    void text(std::string_view value) {
        room(value.size());
        for (const char ch : value) data_.push_back(static_cast<Byte>(ch));
    }

    void blob(std::span<const Byte> value, std::size_t maximum) {
        if (value.size() > maximum || value.size() > std::numeric_limits<std::uint32_t>::max())
            throw Error("encoded blob exceeds limit");
        integer(static_cast<std::uint32_t>(value.size()));
        bytes(value);
    }

    Bytes finish() { return std::move(data_); }

private:
    void room(std::size_t size) const {
        if (size > limit_ - data_.size()) throw Error("encoded object exceeds size limit");
    }
    Bytes data_;
    std::size_t limit_;
};

class Reader {
public:
    explicit Reader(std::span<const Byte> bytes) : data_(bytes) {}

    template <typename T> T integer() {
        static_assert(std::is_unsigned_v<T>);
        const auto part = take(sizeof(T));
        std::uint64_t value = 0;
        for (std::size_t i = 0; i < sizeof(T); ++i)
            value |= static_cast<std::uint64_t>(part[i]) << (8U * i);
        return static_cast<T>(value);
    }

    std::span<const Byte> take(std::size_t size) {
        if (size > remaining()) throw Error("truncated encoding");
        const auto part = data_.subspan(position_, size);
        position_ += size;
        return part;
    }

    Hash hash() {
        const auto part = take(Hash{}.size());
        Hash result{};
        std::copy(part.begin(), part.end(), result.begin());
        return result;
    }

    Bytes blob(std::size_t maximum) {
        const auto size = integer<std::uint32_t>();
        if (size > maximum) throw Error("decoded blob exceeds limit");
        const auto part = take(size);
        return Bytes(part.begin(), part.end());
    }

    std::size_t count(std::size_t maximum, std::size_t minimum_item_bytes) {
        const auto size = integer<std::uint32_t>();
        if (size > maximum || size > remaining() / minimum_item_bytes)
            throw Error("invalid or truncated item count");
        return size;
    }

    std::size_t remaining() const { return data_.size() - position_; }
    void finish() const {
        if (remaining() != 0) throw Error("trailing bytes after encoding");
    }

private:
    std::span<const Byte> data_;
    std::size_t position_ = 0;
};

void output(Writer& writer, const TxOutput& value) {
    writer.integer(value.amount);
    writer.integer(value.scheme);
    writer.bytes(value.owner);
}

TxOutput output(Reader& reader) {
    TxOutput result;
    result.amount = reader.integer<Amount>();
    result.scheme = reader.integer<std::uint16_t>();
    if (result.scheme != ML_DSA_65) throw Error("unsupported output signature scheme");
    result.owner = reader.hash();
    return result;
}

BlockHeader header(Reader& reader) {
    BlockHeader result;
    result.version = reader.integer<std::uint32_t>();
    if (result.version != 1) throw Error("unsupported block version");
    result.network = reader.integer<std::uint32_t>();
    result.previous = reader.hash();
    result.merkle = reader.hash();
    result.timestamp = reader.integer<std::uint64_t>();
    result.bits = reader.integer<std::uint32_t>();
    result.height = reader.integer<std::uint64_t>();
    result.nonce = reader.integer<std::uint64_t>();
    return result;
}

Byte nibble(char value) {
    if (value >= '0' && value <= '9') return static_cast<Byte>(value - '0');
    if (value >= 'a' && value <= 'f') return static_cast<Byte>(value - 'a' + 10);
    if (value >= 'A' && value <= 'F') return static_cast<Byte>(value - 'A' + 10);
    throw Error("invalid hexadecimal character");
}

Hash address_checksum(const Hash& owner) {
    Writer writer(54);
    writer.integer(REGTEST_NETWORK);
    writer.integer(ML_DSA_65);
    writer.bytes(owner);
    return tagged_hash("CupidCoin/address/v1", writer.finish());
}
} // namespace

std::string hex(std::span<const Byte> bytes) {
    constexpr char digits[] = "0123456789abcdef";
    if (bytes.size() > std::string{}.max_size() / 2) throw Error("hexadecimal output too large");
    std::string result(bytes.size() * 2, '0');
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        result[2 * i] = digits[bytes[i] >> 4U];
        result[2 * i + 1] = digits[bytes[i] & 15U];
    }
    return result;
}

Bytes unhex(const std::string& text) {
    if ((text.size() & 1U) != 0) throw Error("hexadecimal text has odd length");
    Bytes result(text.size() / 2);
    for (std::size_t i = 0; i < result.size(); ++i)
        result[i] = static_cast<Byte>((nibble(text[2 * i]) << 4U) | nibble(text[2 * i + 1]));
    return result;
}

Hash hash_from_hex(const std::string& text) {
    if (text.size() != Hash{}.size() * 2) throw Error("hash must contain 96 hexadecimal characters");
    const auto bytes = unhex(text);
    Hash result{};
    std::copy(bytes.begin(), bytes.end(), result.begin());
    return result;
}

bool is_zero(const Hash& hash) {
    return std::all_of(hash.begin(), hash.end(), [](Byte value) { return value == 0; });
}

std::uint64_t unix_time() {
    const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    if (seconds < 0) throw Error("system clock predates Unix epoch");
    return static_cast<std::uint64_t>(seconds);
}

Bytes encode_transaction(const Transaction& tx, bool include_witness) {
    if (tx.inputs.size() > MAX_INPUTS || tx.outputs.size() > MAX_OUTPUTS)
        throw Error("transaction input or output count exceeds limit");
    Writer writer(MAX_TX_BYTES);
    writer.integer(tx.version);
    writer.integer(tx.network);
    writer.integer<Byte>(tx.coinbase ? 1 : 0);
    writer.integer(tx.lock_height);
    writer.integer(tx.coinbase_height);
    writer.integer(tx.coinbase_nonce);
    writer.integer(static_cast<std::uint32_t>(tx.inputs.size()));
    for (const auto& input : tx.inputs) {
        writer.bytes(input.previous.txid);
        writer.integer(input.previous.index);
        writer.integer(input.sequence);
    }
    writer.integer(static_cast<std::uint32_t>(tx.outputs.size()));
    for (const auto& value : tx.outputs) output(writer, value);
    if (include_witness) {
        for (const auto& input : tx.inputs) {
            writer.blob(input.public_key, PUBLIC_KEY_BYTES);
            writer.blob(input.signature, SIGNATURE_BYTES);
        }
    }
    return writer.finish();
}

Transaction decode_transaction(std::span<const Byte> bytes) {
    if (bytes.size() > MAX_TX_BYTES) throw Error("transaction exceeds size limit");
    Reader reader(bytes);
    Transaction tx;
    tx.version = reader.integer<std::uint32_t>();
    if (tx.version != 1) throw Error("unsupported transaction version");
    tx.network = reader.integer<std::uint32_t>();
    const auto kind = reader.integer<Byte>();
    if (kind > 1) throw Error("noncanonical coinbase flag");
    tx.coinbase = kind == 1;
    tx.lock_height = reader.integer<std::uint64_t>();
    tx.coinbase_height = reader.integer<std::uint64_t>();
    tx.coinbase_nonce = reader.integer<std::uint64_t>();
    const auto inputs = reader.count(MAX_INPUTS, INPUT_BASE_BYTES);
    tx.inputs.reserve(inputs);
    for (std::size_t i = 0; i < inputs; ++i) {
        TxInput input;
        input.previous.txid = reader.hash();
        input.previous.index = reader.integer<std::uint32_t>();
        input.sequence = reader.integer<std::uint32_t>();
        tx.inputs.push_back(std::move(input));
    }
    const auto outputs = reader.count(MAX_OUTPUTS, OUTPUT_BYTES);
    tx.outputs.reserve(outputs);
    for (std::size_t i = 0; i < outputs; ++i) tx.outputs.push_back(output(reader));
    for (auto& input : tx.inputs) {
        input.public_key = reader.blob(PUBLIC_KEY_BYTES);
        input.signature = reader.blob(SIGNATURE_BYTES);
    }
    reader.finish();
    return tx;
}

Bytes encode_header(const BlockHeader& value) {
    Writer writer(BLOCK_HEADER_BYTES);
    writer.integer(value.version);
    writer.integer(value.network);
    writer.bytes(value.previous);
    writer.bytes(value.merkle);
    writer.integer(value.timestamp);
    writer.integer(value.bits);
    writer.integer(value.height);
    writer.integer(value.nonce);
    return writer.finish();
}

BlockHeader decode_header(std::span<const Byte> bytes) {
    if (bytes.size() != BLOCK_HEADER_BYTES) throw Error("invalid block header length");
    Reader reader(bytes);
    const auto result = header(reader);
    reader.finish();
    return result;
}

Bytes encode_block(const Block& block) {
    if (block.transactions.size() > MAX_BLOCK_TXS) throw Error("block transaction count exceeds limit");
    Writer writer(MAX_BLOCK_BYTES);
    writer.bytes(encode_header(block.header));
    writer.integer(static_cast<std::uint32_t>(block.transactions.size()));
    for (const auto& tx : block.transactions)
        writer.blob(encode_transaction(tx), MAX_TX_BYTES);
    return writer.finish();
}

Block decode_block(std::span<const Byte> bytes) {
    if (bytes.size() > MAX_BLOCK_BYTES) throw Error("block exceeds size limit");
    Reader reader(bytes);
    Block block;
    block.header = header(reader);
    const auto count = reader.count(MAX_BLOCK_TXS, 4 + 41);
    block.transactions.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
        const auto size = reader.integer<std::uint32_t>();
        if (size > MAX_TX_BYTES) throw Error("block transaction exceeds size limit");
        block.transactions.push_back(decode_transaction(reader.take(size)));
    }
    reader.finish();
    return block;
}

Hash block_body_checksum(std::span<const Byte> body) {
    return tagged_hash("CupidCoin/chainstate-block/v1", body);
}

Hash transaction_id(const Transaction& tx) {
    return tagged_hash("CupidCoin/txid/v1", encode_transaction(tx, false));
}

Hash witness_id(const Transaction& tx) {
    return tagged_hash("CupidCoin/wtxid/v1", encode_transaction(tx));
}

Hash block_id(const BlockHeader& value) {
    return tagged_hash("CupidCoin/block/v1", encode_header(value));
}

Hash merkle_root(const std::vector<Transaction>& transactions) {
    if (transactions.size() > MAX_BLOCK_TXS) throw Error("Merkle leaf count exceeds limit");
    std::vector<Hash> level;
    level.reserve(transactions.size());
    for (const auto& tx : transactions)
        level.push_back(tagged_hash("CupidCoin/merkle-leaf/v1", witness_id(tx)));
    while (level.size() > 1) {
        std::vector<Hash> next;
        next.reserve((level.size() + 1) / 2);
        for (std::size_t i = 0; i < level.size(); i += 2) {
            if (i + 1 == level.size()) {
                next.push_back(level[i]);
            } else {
                Writer pair(96);
                pair.bytes(level[i]);
                pair.bytes(level[i + 1]);
                next.push_back(tagged_hash("CupidCoin/merkle-node/v1", pair.finish()));
            }
        }
        level = std::move(next);
    }
    Writer root(4 + Hash{}.size());
    root.integer(static_cast<std::uint32_t>(transactions.size()));
    if (!level.empty()) root.bytes(level.front());
    return tagged_hash("CupidCoin/merkle-root/v1", root.finish());
}

Bytes signing_message(const Transaction& tx, std::size_t input_index,
                      const std::vector<TxOutput>& prevouts) {
    if (input_index >= tx.inputs.size() || prevouts.size() != tx.inputs.size())
        throw Error("signing requires one previous output per input and a valid index");
    const auto base = encode_transaction(tx, false);
    Writer writer(MAX_TX_BYTES + MAX_INPUTS * OUTPUT_BYTES + 64);
    writer.text("CupidCoin/sighash/v1");
    writer.blob(base, MAX_TX_BYTES);
    writer.integer(static_cast<std::uint32_t>(input_index));
    writer.integer(static_cast<std::uint32_t>(prevouts.size()));
    for (const auto& previous : prevouts) output(writer, previous);
    return writer.finish();
}

std::string address(const Hash& owner) {
    if (is_zero(owner)) throw Error("zero public-key commitment has no address");
    const auto checksum = address_checksum(owner);
    return "cpr1" + hex(owner) + hex(std::span<const Byte>(checksum).first(6));
}

Hash parse_address(const std::string& value) {
    if (value.size() != 112 || !value.starts_with("cpr1"))
        throw Error("expected a CupidCoin regtest address");
    for (std::size_t i = 4; i < value.size(); ++i) {
        if (!((value[i] >= '0' && value[i] <= '9') || (value[i] >= 'a' && value[i] <= 'f')))
            throw Error("address must use lowercase hexadecimal");
    }
    const auto owner = hash_from_hex(value.substr(4, 96));
    if (is_zero(owner)) throw Error("zero public-key commitment has no address");
    const auto expected = address_checksum(owner);
    const auto supplied = unhex(value.substr(100));
    unsigned difference = 0;
    for (std::size_t i = 0; i < supplied.size(); ++i)
        difference |= static_cast<unsigned>(supplied[i] ^ expected[i]);
    if (difference != 0) throw Error("address checksum mismatch");
    return owner;
}
} // namespace cupid
