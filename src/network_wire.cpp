// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "network_wire.hpp"
#include "cupid/crypto.hpp"
#include "peer_discovery.hpp"
#include <algorithm>

namespace cupid::wire {
namespace {
Hash checksum(std::uint32_t network, Byte type, std::span<const Byte> payload) {
    const std::array<Byte, 5> prefix{
        static_cast<Byte>(network), static_cast<Byte>(network >> 8),
        static_cast<Byte>(network >> 16), static_cast<Byte>(network >> 24), type
    };
    return tagged_hash_parts("CupidCoin/wire/v1", {prefix, payload});
}
} // namespace

void put32(Bytes& bytes, std::uint32_t value) {
    for (unsigned i = 0; i < 4; ++i)
        bytes.push_back(static_cast<Byte>(value >> (8U * i)));
}

std::uint32_t get32(std::span<const Byte> bytes) {
    if (bytes.size() < 4) throw Error("truncated wire integer");
    std::uint32_t result = 0;
    for (unsigned i = 0; i < 4; ++i)
        result |= static_cast<std::uint32_t>(bytes[i]) << (8U * i);
    return result;
}

void put_hash(Bytes& bytes, const Hash& hash) {
    bytes.insert(bytes.end(), hash.begin(), hash.end());
}

Hash get_hash(std::span<const Byte> bytes) {
    if (bytes.size() != HASH_BYTES) throw Error("invalid wire hash length");
    Hash hash{};
    std::copy(bytes.begin(), bytes.end(), hash.begin());
    return hash;
}

bool valid_message_size(Byte type, std::size_t size) {
    switch (type) {
    case HELLO: return size == 8 + HASH_BYTES;
    case GETHEADERS:
        return size >= 4 + HASH_BYTES && size <= 4 + MAX_LOCATORS * HASH_BYTES &&
               (size - 4) % HASH_BYTES == 0;
    case HEADERS:
        return size >= PAGE_PREFIX_BYTES &&
               size <= PAGE_PREFIX_BYTES + PAGE_HEADERS * BLOCK_HEADER_BYTES &&
               (size - PAGE_PREFIX_BYTES) % BLOCK_HEADER_BYTES == 0;
    case GETBLOCK:
    case GET_BODY_BY_ID:
    case GET_BODY_SESSION:
    case BODY_UNAVAILABLE:
    case ACK: return size == HASH_BYTES;
    case OFFER_BLOCK: return size == BLOCK_HEADER_BYTES;
    case BLOCK: return size >= BLOCK_HEADER_BYTES + 4 && size <= MAX_BLOCK_BYTES;
    case TX: return size >= 41 && size <= MAX_TX_BYTES;
    case PEERS:
        return size >= 1 && size <= 1 + MAX_PEER_RECORDS * transport::PEER_RECORD_BYTES &&
               (size - 1) % transport::PEER_RECORD_BYTES == 0;
    case GETPEERS:
    case DEFER_BLOCK:
    case DONE:
    case FAILURE: return size == 0;
    default: return false;
    }
}

MessageHeader decode_frame_header(const EncodedHeader& header,
                                  std::initializer_list<Byte> allowed) {
    if (!std::equal(MAGIC.begin(), MAGIC.end(), header.begin())) throw Error("wrong wire magic");
    MessageHeader result;
    result.type = header[8];
    result.payload_size = get32(std::span<const Byte>(header).subspan(9, 4));
    if (!valid_message_size(result.type, result.payload_size))
        throw Error("invalid wire message type or size");
    if (result.type != FAILURE && std::find(allowed.begin(), allowed.end(), result.type) == allowed.end())
        throw Error("unexpected wire message");
    std::copy(header.begin() + 13, header.end(), result.digest.begin());
    return result;
}

EncodedHeader encode_frame_header(std::uint32_t network, Byte type,
                                  std::span<const Byte> payload) {
    if (!valid_message_size(type, payload.size())) throw Error("invalid wire message size");
    const auto digest = checksum(network, type, payload);
    EncodedHeader header{};
    std::copy(MAGIC.begin(), MAGIC.end(), header.begin());
    header[8] = type;
    const auto size = static_cast<std::uint32_t>(payload.size());
    for (unsigned i = 0; i < 4; ++i)
        header[9 + i] = static_cast<Byte>(size >> (8U * i));
    std::copy(digest.begin(), digest.begin() + 16, header.begin() + 13);
    return header;
}

void check_frame_payload(std::uint32_t network, const MessageHeader& header,
                         std::span<const Byte> payload) {
    if (payload.size() != header.payload_size) throw Error("truncated peer payload");
    const auto digest = checksum(network, header.type, payload);
    if (!std::equal(header.digest.begin(), header.digest.end(), digest.begin()))
        throw Error("wire checksum mismatch");
    if (header.type == FAILURE) throw Error("peer rejected the request");
}

Bytes greeting(std::uint32_t network, const Hash& genesis) {
    Bytes payload;
    put32(payload, WIRE_VERSION);
    put32(payload, network);
    payload.insert(payload.end(), genesis.begin(), genesis.end());
    return payload;
}

void check_greeting(Byte type, std::span<const Byte> received,
                    std::span<const Byte> expected) {
    if (type != HELLO || !std::equal(received.begin(), received.end(), expected.begin(), expected.end()))
        throw Error("peer protocol version, network or genesis does not match");
}

bool check_historical_reply(Byte type, std::span<const Byte> payload, const Hash& id, const Hash& body_hash) {
    if (type == BODY_UNAVAILABLE) {
        if (get_hash(payload) != id) throw Error("peer reported a different block unavailable");
        return false;
    }
    if (type != BLOCK || !valid_message_size(type, payload.size()) ||
        block_id(decode_header(payload.first(BLOCK_HEADER_BYTES))) != id)
        throw Error("peer returned an unrequested historical block");
    if (block_body_checksum(payload) != body_hash)
        throw Error("historical block body checksum differs from validated entry");
    return true;
}

Bytes encode_locator(const std::vector<Hash>& locator) {
    if (locator.empty() || locator.size() > MAX_LOCATORS) throw Error("invalid block locator count");
    Bytes payload;
    put32(payload, static_cast<std::uint32_t>(locator.size()));
    for (const auto& id : locator) put_hash(payload, id);
    return payload;
}

std::vector<Hash> decode_locator(std::span<const Byte> payload) {
    if (!valid_message_size(GETHEADERS, payload.size())) throw Error("invalid block locator length");
    const auto count = get32(payload);
    payload = payload.subspan(4);
    if (count != payload.size() / HASH_BYTES) throw Error("invalid block locator count");
    std::vector<Hash> result;
    for (std::uint32_t i = 0; i < count; ++i) {
        const auto id = get_hash(payload.first(HASH_BYTES));
        if (std::find(result.begin(), result.end(), id) != result.end())
            throw Error("duplicate block locator");
        result.push_back(id);
        payload = payload.subspan(HASH_BYTES);
    }
    return result;
}
} // namespace cupid::wire
