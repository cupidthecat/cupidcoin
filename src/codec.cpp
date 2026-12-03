// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "cupid/codec.hpp"
#include "cupid/crypto.hpp"
#include "cupid/wallet_payment.hpp"
#include "bech32m.hpp"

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
    std::size_t size() const { return data_.size(); }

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

Bytes encode_payment_request(const PaymentRequest& request, std::uint32_t network) {
    (void)inspect_payment_request(request, network);
    Writer writer(MAX_PAYMENT_REQUEST_BYTES);
    writer.text("CPRQ");
    writer.integer(static_cast<std::uint32_t>(request.mode));
    writer.blob(encode_transaction(request.transaction), MAX_UNSIGNED_TRANSACTION_BYTES);
    writer.integer(static_cast<std::uint32_t>(request.parents.size()));
    for (const auto& parent : request.parents)
        writer.blob(encode_transaction(parent), MAX_UNSIGNED_TRANSACTION_BYTES);
    return writer.finish();
}

PaymentRequest decode_payment_request(std::span<const Byte> bytes, std::uint32_t network) {
    if (bytes.size() > MAX_PAYMENT_REQUEST_BYTES) throw Error("payment request exceeds size limit");
    Reader reader(bytes);
    constexpr std::array<Byte, 4> magic{'C', 'P', 'R', 'Q'};
    const auto prefix = reader.take(magic.size());
    if (!std::equal(prefix.begin(), prefix.end(), magic.begin()))
        throw Error("unsupported payment request format");
    const auto version = reader.integer<std::uint32_t>();
    if (version != 2 && version != 3) throw Error("unsupported payment request format");
    const auto size = reader.integer<std::uint32_t>();
    if (size > MAX_UNSIGNED_TRANSACTION_BYTES) throw Error("unsigned payment exceeds size limit");
    PaymentRequest request{decode_transaction(reader.take(size)), {}, static_cast<PaymentRequestMode>(version)};
    const auto count = reader.count(MAX_INPUTS, 4 + 41);
    if (count == 0 || count > request.transaction.inputs.size()) throw Error("invalid payment parent count");
    request.parents.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
        const auto length = reader.integer<std::uint32_t>();
        if (length > MAX_UNSIGNED_TRANSACTION_BYTES) throw Error("payment parent exceeds size limit");
        request.parents.push_back(decode_transaction(reader.take(length)));
    }
    reader.finish();
    (void)inspect_payment_request(request, network);
    return request;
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

namespace {
std::vector<Hash> witness_leaves(const std::vector<Transaction>& transactions) {
    if (transactions.size() > MAX_BLOCK_TXS) throw Error("Merkle leaf count exceeds limit");
    std::vector<Hash> level;
    level.reserve(transactions.size());
    for (const auto& tx : transactions)
        level.push_back(tagged_hash("CupidCoin/merkle-leaf/v1", witness_id(tx)));
    return level;
}

Hash merkle_parent(const Hash& left, const Hash& right) {
    std::array<Byte, Hash{}.size() * 2> pair;
    auto middle = std::copy(left.begin(), left.end(), pair.begin());
    std::copy(right.begin(), right.end(), middle);
    return tagged_hash("CupidCoin/merkle-node/v1", pair);
}

void reduce_level(std::vector<Hash>& level) {
    std::size_t out = 0;
    for (std::size_t i = 0; i < level.size(); i += 2) {
        level[out++] = i + 1 < level.size() ? merkle_parent(level[i], level[i + 1]) : level[i];
    }
    level.resize(out);
}

Hash bind_merkle_count(std::uint32_t count, std::span<const Byte> top) {
    Writer root(4 + Hash{}.size());
    root.integer(count);
    root.bytes(top);
    return tagged_hash("CupidCoin/merkle-root/v1", root.finish());
}

bool valid_position(std::uint32_t count, std::uint32_t index) {
    return count <= MAX_BLOCK_TXS && index < count;
}

// Called with a validated position, so the next width cannot overflow.
std::size_t path_length(std::uint32_t count, std::uint32_t index) {
    std::size_t length = 0;
    while (count > 1) {
        if ((index ^ 1U) < count) ++length;
        index /= 2;
        count = (count + 1) / 2;
    }
    return length;
}
} // namespace

Hash merkle_root(const std::vector<Transaction>& transactions) {
    auto level = witness_leaves(transactions);
    if (level.empty()) return bind_merkle_count(0, {});
    while (level.size() > 1) reduce_level(level);
    return bind_merkle_count(static_cast<std::uint32_t>(transactions.size()), level.front());
}

WitnessInclusionProof make_witness_proof(const std::vector<Transaction>& transactions,
                                        std::size_t index) {
    if (index >= transactions.size()) throw Error("Merkle position outside block");
    auto level = witness_leaves(transactions);
    WitnessInclusionProof proof{static_cast<std::uint32_t>(level.size()),
                                static_cast<std::uint32_t>(index), {}};
    while (level.size() > 1) {
        const auto sibling = index ^ 1U;
        if (sibling < level.size()) proof.siblings.push_back(level[sibling]);
        reduce_level(level);
        index /= 2;
    }
    return proof;
}

bool verify_witness_proof(const Hash& witness, const WitnessInclusionProof& proof,
                          const Hash& expected_root) {
    auto width = proof.transaction_count;
    auto index = proof.index;
    if (!valid_position(width, index) || proof.siblings.size() != path_length(width, index))
        return false;
    auto node = tagged_hash("CupidCoin/merkle-leaf/v1", witness);
    auto sibling = proof.siblings.begin();
    while (width > 1) {
        if ((index ^ 1U) < width) {
            node = (index & 1U) ? merkle_parent(*sibling, node) : merkle_parent(node, *sibling);
            ++sibling;
        }
        width = (width + 1) / 2;
        index /= 2;
    }
    return bind_merkle_count(proof.transaction_count, node) == expected_root;
}

Bytes encode_witness_proof(const WitnessInclusionProof& proof) {
    if (!valid_position(proof.transaction_count, proof.index) ||
        proof.siblings.size() != path_length(proof.transaction_count, proof.index))
        throw Error("Invalid witness inclusion path");
    Writer writer(12 + proof.siblings.size() * Hash{}.size());
    writer.integer<std::uint32_t>(1);
    writer.integer(proof.transaction_count);
    writer.integer(proof.index);
    for (const auto& sibling : proof.siblings) writer.bytes(sibling);
    return writer.finish();
}

WitnessInclusionProof decode_witness_proof(std::span<const Byte> bytes) {
    Reader reader(bytes);
    if (reader.integer<std::uint32_t>() != 1) throw Error("Unknown witness proof version");
    WitnessInclusionProof proof;
    proof.transaction_count = reader.integer<std::uint32_t>();
    proof.index = reader.integer<std::uint32_t>();
    if (!valid_position(proof.transaction_count, proof.index))
        throw Error("Invalid witness proof position");
    const auto length = path_length(proof.transaction_count, proof.index);
    if (reader.remaining() != length * Hash{}.size()) throw Error("Invalid witness proof size");
    proof.siblings.reserve(length);
    for (std::size_t i = 0; i < length; ++i) proof.siblings.push_back(reader.hash());
    return proof;
}

namespace {
struct SigningFrame {
    Bytes data;
    std::size_t index_offset;
};

SigningFrame encode_signing_frame(const Transaction& tx, std::size_t input_index,
                                  const std::vector<TxOutput>& prevouts) {
    if (input_index >= tx.inputs.size() || prevouts.size() != tx.inputs.size())
        throw Error("signing requires one previous output per input and a valid index");
    const auto base = encode_transaction(tx, false);
    Writer writer(MAX_TX_BYTES + MAX_INPUTS * OUTPUT_BYTES + 64);
    writer.text("CupidCoin/sighash/v1");
    writer.blob(base, MAX_TX_BYTES);
    const auto index_offset = writer.size();
    writer.integer(static_cast<std::uint32_t>(input_index));
    writer.integer(static_cast<std::uint32_t>(prevouts.size()));
    for (const auto& previous : prevouts) output(writer, previous);
    return {writer.finish(), index_offset};
}
} // namespace

Bytes signing_message(const Transaction& tx, std::size_t input_index,
                      const std::vector<TxOutput>& prevouts) {
    return encode_signing_frame(tx, input_index, prevouts).data;
}

void for_each_signing_message(const Transaction& tx, const std::vector<TxOutput>& prevouts,
                              const std::function<void(std::size_t, std::span<const Byte>)>& consume) {
    const auto count = tx.inputs.size();
    auto frame = encode_signing_frame(tx, 0, prevouts);
    for (std::size_t i = 0; i < count; ++i) {
        // The fixed-width little-endian index is the only input-specific field.
        for (std::size_t b = 0; b < sizeof(std::uint32_t); ++b)
            frame.data[frame.index_offset + b] = static_cast<Byte>(static_cast<std::uint32_t>(i) >> (8 * b));
        consume(i, frame.data);
    }
}

std::string address(const Hash& owner) {
    if (is_zero(owner)) throw Error("zero public-key commitment has no address");
    const auto checksum = address_checksum(owner);
    return "cpr1" + hex(owner) + hex(std::span<const Byte>(checksum).first(6));
}

namespace {
std::string_view address_prefix(std::uint32_t network) {
    if (network == REGTEST_NETWORK) return "cprt";
    if (network == PRIVATE_TEST_NETWORK) return "cpvt";
    if (network == TESTNET_V1_NETWORK) return "cpt";
    throw Error("unsupported payment address network");
}
}

Hash testnet_v1_rules_hash() {
    constexpr auto params = testnet_v1_params();
    Writer fields(256);
    fields.integer(params.network);
    fields.integer(params.pow_limit_bits);
    fields.integer(params.genesis_timestamp);
    fields.integer(params.target_spacing);
    fields.integer(params.asert->half_life);
    fields.integer(params.asert->initial_bits);
    fields.integer(params.halving_interval);
    fields.integer(params.coinbase_maturity);
    fields.integer(params.max_future_seconds);
    fields.integer(INITIAL_SUBSIDY);
    fields.integer(COIN);
    fields.integer(MAX_MONEY);
    fields.integer(ML_DSA_65);
    for (const auto value : {PUBLIC_KEY_BYTES, SIGNATURE_BYTES, MAX_TX_BYTES, MAX_BLOCK_BYTES,
                             MAX_INPUTS, MAX_OUTPUTS, MAX_BLOCK_TXS, MAX_BLOCK_SIGNATURES,
                             MEDIAN_TIME_WINDOW})
        fields.integer(static_cast<std::uint64_t>(value));
    return tagged_hash("CupidCoin/testnet-v1/rules/v1", fields.finish());
}

std::string address(const Hash& owner, std::uint32_t network, AddressFormat format) {
    const auto prefix = address_prefix(network);
    switch (format) {
    case AddressFormat::legacy:
        if (network != REGTEST_NETWORK) throw Error("legacy addresses are regtest only");
        return address(owner);
    case AddressFormat::bech32m: return bech32m::owner_address(prefix, owner);
    }
    throw Error("unsupported payment address format");
}

Hash parse_address(const std::string& value) {
    return parse_address(value, REGTEST_NETWORK);
}

Hash parse_address(const std::string& value, std::uint32_t network) {
    const auto prefix = address_prefix(network);
    if (!value.starts_with("cpr1")) return bech32m::parse_owner(prefix, value);
    if (network != REGTEST_NETWORK) throw Error("legacy addresses are regtest only");
    if (value.size() != 112)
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
