// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "chainstate_sqlite.hpp"
#include <algorithm>

namespace cupid::chainstate_block_metadata {
using chainstate_sqlite::Statement;
using chainstate_sqlite::execute;
inline constexpr int VERSION = 4;
static_assert(BLOCK_HEADER_BYTES == 132 && Hash{}.size() == 48);
inline constexpr char TABLE[] =
    "CREATE TABLE block_metadata(arrival INTEGER PRIMARY KEY REFERENCES blocks(arrival) CHECK(arrival>0),"
    "id BLOB UNIQUE NOT NULL CHECK(length(id)=48),header BLOB NOT NULL CHECK(length(header)=132),"
    "body_hash BLOB NOT NULL CHECK(length(body_hash)=48))";
static_assert(sizeof(TABLE) - 1 <= 256);

inline void check_definition(sqlite3* database, bool enabled) {
    Statement query(database, "SELECT type,CASE WHEN typeof(sql)='text' AND length(sql)<=256 THEN sql ELSE '' END "
                              "FROM sqlite_schema WHERE name='block_metadata'");
    if (!enabled) {
        if (query.row()) throw Error("block metadata requires its schema version");
        return;
    }
    if (!query.row() || query.text(0) != "table" || query.text(1) != TABLE || query.row())
        throw Error("block metadata table definition is inconsistent");
}

inline void check_count(sqlite3* database) {
    Statement query(database, "SELECT (SELECT count(*) FROM blocks),"
                              "(SELECT count(*) FROM block_metadata)");
    if (!query.row() || query.number(0) != query.number(1) || query.row())
        throw Error("block metadata row count differs from retained history");
}

inline void check_integrity(sqlite3* database) {
    check_definition(database, true);
    // quick_check does not compare UNIQUE index contents with the table.
    Statement query(database, "PRAGMA integrity_check(block_metadata)");
    if (!query.row() || query.text(0) != "ok" || query.row())
        throw Error("block metadata index integrity check failed");
}

/** Each arrival is checked against the independently validated body or entry.
 * A missing, extra or different record is corruption, never unavailability. */
inline void check_record(sqlite3* database, sqlite3_int64 arrival, const Hash& id,
                         std::span<const Byte> header, const Hash& checksum) {
    Statement query(database, "SELECT id,header,body_hash FROM block_metadata WHERE arrival=?1");
    query.number(1, arrival);
    if (arrival <= 0 || !query.row() ||
        !std::ranges::equal(query.bytes(0, 48), id) ||
        !std::ranges::equal(query.bytes(1, BLOCK_HEADER_BYTES), header) ||
        !std::ranges::equal(query.bytes(2, 48), checksum) || query.row())
        throw Error("block metadata differs from canonical history");
}

inline BlockHeader omitted_header(sqlite3* database, sqlite3_int64 arrival, const Hash& id, const Hash& checksum) {
    Statement query(database, "SELECT id,header,body_hash FROM block_metadata WHERE arrival=?1");
    query.number(1, arrival);
    if (arrival <= 0 || !query.row() || !std::ranges::equal(query.bytes(0, 48), id) ||
        !std::ranges::equal(query.bytes(2, 48), checksum))
        throw Error("block metadata differs from the omitted body identity");
    const auto header = decode_header(query.bytes(1, BLOCK_HEADER_BYTES));
    if (block_id(header) != id || query.row()) throw Error("block metadata differs from the omitted body identity");
    return header;
}

inline Block checked_block(const Hash& id, const Bytes& body, const Hash& checksum) {
    if (block_body_checksum(body) != checksum) throw Error("chainstate block checksum failed");
    auto block = decode_block(body);
    if (block_id(block.header) != id || encode_block(block) != body)
        throw Error("chainstate block identity or encoding is inconsistent");
    return block;
}

inline Block read_block(sqlite3* database, bool enabled, const Hash& id, const Hash& expected_body_hash) {
    Statement query(database, "SELECT body,body_hash,arrival FROM blocks WHERE id=?1");
    query.bytes(1, id);
    if (!query.row()) throw Error("stored block body is missing");
    const auto body = query.bytes(0, MAX_BLOCK_BYTES);
    const auto stored_checksum = query.bytes(1, 48);
    Hash checksum{};
    if (stored_checksum.size() != checksum.size()) throw Error("chainstate fixed-width field has wrong length");
    std::ranges::copy(stored_checksum, checksum.begin());
    const auto arrival = query.number(2);
    if (query.row()) throw Error("stored block body is duplicated");
    auto block = checked_block(id, body, checksum);
    if (checksum != expected_body_hash) throw Error("stored block body differs from the loaded chain index");
    if (enabled) check_record(database, arrival, id, encode_header(block.header), checksum);
    return block;
}

inline void insert(sqlite3* database, sqlite3_int64 arrival, const Hash& id,
                   const ChainEntry& entry) {
    const auto header = encode_header(entry.header);
    if (block_id(entry.header) != id) throw Error("block metadata identity differs from validated entry");
    Statement query(database, "INSERT INTO block_metadata(arrival,id,header,body_hash) VALUES(?1,?2,?3,?4)");
    query.number(1, arrival);
    query.bytes(2, id);
    query.bytes(3, header);
    query.bytes(4, entry.body_hash);
    query.done();
    check_record(database, arrival, id, header, entry.body_hash);
}
} // namespace cupid::chainstate_block_metadata
