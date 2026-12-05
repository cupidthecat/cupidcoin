// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "cupid/codec.hpp"
#include <initializer_list>

namespace cupid::wire {
inline constexpr std::array<Byte, 8> MAGIC{'C','P','R','P','2','P','0','1'};
inline constexpr std::uint32_t WIRE_VERSION = 2;
inline constexpr Byte HELLO = 1, GETHEADERS = 2, BLOCK = 3, DONE = 4, TX = 5, ACK = 6;
inline constexpr Byte HEADERS = 7, GETBLOCK = 8, GETPEERS = 9, PEERS = 10;
inline constexpr Byte OFFER_BLOCK = 11, DEFER_BLOCK = 12, FAILURE = 255;
inline constexpr Byte GET_BODY_BY_ID = 13, BODY_UNAVAILABLE = 14, GET_BODY_SESSION = 15;
inline constexpr std::size_t MAX_BODY_SESSION_REQUESTS = 16;
inline constexpr std::size_t MAX_PEER_RECORDS = 8;
inline constexpr std::size_t MAX_STREAM_BYTES = 134'217'728;
inline constexpr std::size_t MAX_LOCATORS = 80;
// Even a full page of maximum-size block bodies fits in the stream budget.
inline constexpr std::size_t PAGE_HEADERS = 16;
inline constexpr std::size_t HASH_BYTES = Hash{}.size();
inline constexpr std::size_t PAGE_PREFIX_BYTES = HASH_BYTES + 1 + 4;
inline constexpr std::size_t FRAME_HEADER_BYTES = 29;
using EncodedHeader = std::array<Byte, FRAME_HEADER_BYTES>;

struct MessageHeader {
    Byte type{};
    std::size_t payload_size = 0;
    std::array<Byte, 16> digest{};
};

void put32(Bytes& bytes, std::uint32_t value);
std::uint32_t get32(std::span<const Byte> bytes);
void put_hash(Bytes& bytes, const Hash& hash);
Hash get_hash(std::span<const Byte> bytes);
bool valid_message_size(Byte type, std::size_t size);

/** Validate framing, phase and length before a caller admits payload storage. */
MessageHeader decode_frame_header(const EncodedHeader& header,
                                  std::initializer_list<Byte> allowed);
EncodedHeader encode_frame_header(std::uint32_t network, Byte type,
                                  std::span<const Byte> payload);
/** Verify a complete admitted payload; FAILURE remains a peer rejection. */
void check_frame_payload(std::uint32_t network, const MessageHeader& header,
                         std::span<const Byte> payload);
Bytes greeting(std::uint32_t network, const Hash& genesis);
void check_greeting(Byte type, std::span<const Byte> received,
                    std::span<const Byte> expected);
/** A verified by-ID frame either supplies the committed bytes or names the unavailable ID. */
bool check_historical_reply(Byte type, std::span<const Byte> payload, const Hash& id, const Hash& body_hash);
Bytes encode_locator(const std::vector<Hash>& locator);
std::vector<Hash> decode_locator(std::span<const Byte> payload);
} // namespace cupid::wire
