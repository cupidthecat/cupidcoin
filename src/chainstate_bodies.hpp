// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "cupid/chainstate.hpp"
#include "cupid/crypto.hpp"
#include "chainstate_sqlite.hpp"
#include "chainstate_snapshot.hpp"
#include <algorithm>

namespace cupid::chainstate_bodies {
using chainstate_sqlite::Statement;
inline constexpr int VERSION = 5;
static_assert(BLOCK_HEADER_BYTES + 4 == 136 && MAX_BLOCK_BYTES == 4194304 && Hash{}.size() == 48);
inline constexpr char TABLE[] =
    "CREATE TABLE block_bodies(arrival INTEGER PRIMARY KEY REFERENCES blocks(arrival),body BLOB,omitted BLOB,"
    "CHECK((length(body) BETWEEN 136 AND 4194304) IS TRUE AND omitted IS NULL"
    " OR (body IS NULL AND length(omitted) IS 48))) STRICT";
static_assert(sizeof(TABLE) - 1 <= 256);

inline void check_definition(sqlite3* database, bool enabled) {
    Statement query(database, "SELECT type,CASE WHEN typeof(sql)='text' AND length(sql)<=256 THEN sql ELSE '' END "
                              "FROM sqlite_schema WHERE name='block_bodies'");
    if (!enabled) {
        if (query.row()) throw Error("separate block bodies require their schema version");
        return;
    }
    if (!query.row() || query.text(0) != "table" || query.text(1) != TABLE || query.row())
        throw Error("block body table definition is inconsistent");
    Statement inline_body(database, "SELECT 1 FROM pragma_table_xinfo('blocks') WHERE name='body'");
    if (inline_body.row()) throw Error("separate block bodies cannot also be stored in the accepted index");
}

inline void check_coverage(sqlite3* database) {
    Statement counts(database, "SELECT (SELECT count(*) FROM blocks),(SELECT count(*) FROM block_bodies)");
    if (!counts.row() || counts.number(0) != counts.number(1) || counts.row())
        throw Error("block body record count differs from accepted history");
    Statement foreign_keys(database, "PRAGMA foreign_key_check(block_bodies)");
    if (foreign_keys.row()) throw Error("block body record has no matching accepted block");
}

inline Hash omission_checksum(sqlite3_int64 arrival, const Hash& id, const Hash& body_hash) {
    auto bytes = chainstate_snapshot::encode_size(static_cast<std::uint64_t>(arrival));
    bytes.insert(bytes.end(), id.begin(), id.end());
    bytes.insert(bytes.end(), body_hash.begin(), body_hash.end());
    return tagged_hash("CupidCoin/chainstate-body-omission/v1", bytes);
}

/** Missing storage is distinct from a readable omission bound to this arrival. */
inline bool check_presence(const Statement& query, bool has_body, int omitted, sqlite3_int64 arrival,
                           const Hash& id, const Hash& body_hash) {
    if (has_body) {
        if (!query.null(omitted)) throw Error("retained block body also has an omission record");
        return true;
    }
    if (query.null(omitted)) throw Error("stored block body record is missing");
    if (!std::ranges::equal(query.bytes(omitted, Hash{}.size()), omission_checksum(arrival, id, body_hash)))
        throw Error("block body omission does not match accepted history");
    return false;
}
} // namespace cupid::chainstate_bodies
