// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "../src/restart_metadata_shadow.hpp"
#include "persistent_tip_support.hpp"
#include <cerrno>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <map>
#include <set>
#include <sys/stat.h>

void* operator new(std::size_t size) { return allocation_fault::allocate(size); }
void* operator new[](std::size_t size) { return allocation_fault::allocate(size); }
void operator delete(void* value) noexcept { std::free(value); }
void operator delete[](void* value) noexcept { std::free(value); }
void operator delete(void* value, std::size_t) noexcept { std::free(value); }
void operator delete[](void* value, std::size_t) noexcept { std::free(value); }

namespace file_fault {
enum class Mode { none, write, short_write, flush, close, read, file_sync, directory_sync };
inline thread_local Mode mode = Mode::none;
inline thread_local std::FILE* target = nullptr;
inline thread_local bool reached = false;
inline thread_local bool file_synced = false;
inline thread_local unsigned reads = 0;
inline thread_local sqlite3* close_target = nullptr;
inline thread_local bool close_reached = false;
}
#ifdef __linux__
extern "C" std::size_t __real_fwrite(const void*, std::size_t, std::size_t, std::FILE*);
extern "C" std::size_t __real_fread(void*, std::size_t, std::size_t, std::FILE*);
extern "C" int __real_fflush(std::FILE*);
extern "C" int __real_fclose(std::FILE*);
extern "C" int __real_fsync(int);
extern "C" int __real_sqlite3_close(sqlite3*);
extern "C" std::size_t __wrap_fwrite(const void* data, std::size_t size, std::size_t count, std::FILE* file) {
    using namespace file_fault;
    if (mode != Mode::none && !target) target = file;
    if (file == target && !reached) {
        if (mode == Mode::write) { reached = true; errno = EIO; return 0; }
        if (mode == Mode::short_write && count > 1) {
            reached = true;
            return __real_fwrite(data, size, 1, file);
        }
    }
    return __real_fwrite(data, size, count, file);
}
extern "C" std::size_t __wrap_fread(void* data, std::size_t size, std::size_t count, std::FILE* file) {
    using namespace file_fault;
    if (mode != Mode::none && !target) target = file;
    if (file == target && mode == Mode::read && ++reads == 2) {
        reached = true;
        errno = EIO;
        return 0;
    }
    return __real_fread(data, size, count, file);
}
extern "C" int __wrap_fflush(std::FILE* file) {
    using namespace file_fault;
    if (file == target && mode == Mode::flush && !reached) {
        reached = true;
        errno = EIO;
        return EOF;
    }
    return __real_fflush(file);
}
extern "C" int __wrap_fclose(std::FILE* file) {
    using namespace file_fault;
    const bool fail = file == target && mode == Mode::close && !reached;
    const auto result = __real_fclose(file);
    if (file == target) target = nullptr;
    if (fail) { reached = true; errno = EIO; return EOF; }
    return result;
}
extern "C" int __wrap_fsync(int fd) {
    using namespace file_fault;
    if (target && ::fileno(target) == fd) {
        if (mode == Mode::file_sync) { reached = true; errno = EIO; return -1; }
        file_synced = true;
    } else if (mode == Mode::directory_sync && file_synced && !target) {
        struct stat info{};
        if (::fstat(fd, &info) == 0 && S_ISDIR(info.st_mode)) {
            reached = true; errno = EIO; return -1;
        }
    }
    return __real_fsync(fd);
}
extern "C" int __wrap_sqlite3_close(sqlite3* database) {
    if (database == file_fault::close_target && !file_fault::close_reached) {
        file_fault::close_reached = true;
        // SQLITE_BUSY leaves the handle open. Production cleanup must close it;
        // the hook does not conceal a leaked connection by closing it itself.
        return SQLITE_BUSY;
    }
    return __real_sqlite3_close(database);
}
#endif

namespace {
using namespace persistent_test;
using namespace cupid::detail;
namespace fs = std::filesystem;
constexpr MetadataShadowLimits LIMITS{1'000'000, 400'000'000};
constexpr std::string_view NODE_TAG = "CupidCoin/entry-index-node/v1";
using Nodes = std::map<Hash, Bytes>;
enum class Fault { none, insert, read, commit, late_insert, late_read, late_commit, rewalk, extra, close };

class Capture {
public:
    struct State {
        sqlite3* db = nullptr;
        bool shadow = false, live = false, closed = false, interrupt = false, in_callback = false;
        std::uint64_t inserts = 0, statements = 0, commits = 0, acknowledged_batches = 0;
        std::uint64_t awaiting_ack = 0;
    };
    Capture() {
        if (active_) throw Error("overlapping shadow test capture");
        active_ = this;
        if (sqlite3_auto_extension(reinterpret_cast<void(*)()>(opened)) != SQLITE_OK)
            throw Error("cannot capture shadow test workspaces");
    }
    ~Capture() {
        sqlite3_cancel_auto_extension(reinterpret_cast<void(*)()>(opened));
        for (auto& state : states_) if (state.db) {
            sqlite3_trace_v2(state.db, 0, nullptr, nullptr);
            sqlite3_set_authorizer(state.db, nullptr, nullptr);
            sqlite3_commit_hook(state.db, nullptr, nullptr);
            sqlite3_progress_handler(state.db, 0, nullptr, nullptr);
        }
        file_fault::close_target = nullptr;
        active_ = nullptr;
    }
    State& live() {
        for (auto& state : states_) if (state.live && state.db) return state;
        throw Error("metadata source connection was not captured");
    }
    State& last_shadow() {
        for (std::size_t i = used_; i != 0; --i) if (states_[i - 1].shadow) return states_[i - 1];
        throw Error("metadata shadow connection was not captured");
    }
    void set_fault(Fault value) {
        mode = value;
        reached = false;
        file_fault::close_target = nullptr;
        file_fault::close_reached = false;
    }
    std::size_t opened_count() const noexcept { return used_; }
    bool reached = false;
    Fault mode = Fault::none;
    std::string extra_sql;
private:
    static int opened(sqlite3* db, char**, const sqlite3_api_routines*) noexcept {
        if (!active_ || active_->used_ == active_->states_.size()) return SQLITE_ERROR;
        auto& state = active_->states_[active_->used_++];
        state.db = db;
        if (sqlite3_trace_v2(db, SQLITE_TRACE_STMT | SQLITE_TRACE_CLOSE, trace, &state) != SQLITE_OK ||
            sqlite3_set_authorizer(db, authorize, &state) != SQLITE_OK) return SQLITE_ERROR;
        sqlite3_commit_hook(db, commit, &state);
        sqlite3_progress_handler(db, 1, progress, &state);
        return SQLITE_OK;
    }
    static int trace(unsigned event, void* context, void* object, void*) noexcept {
        auto& state = *static_cast<State*>(context);
        if (event == SQLITE_TRACE_CLOSE) {
            if (file_fault::close_target == state.db) file_fault::close_target = nullptr;
            state.db = nullptr;
            state.closed = true;
            return 0;
        }
        if (event != SQLITE_TRACE_STMT || state.in_callback) return 0;
        const auto* sql = sqlite3_sql(static_cast<sqlite3_stmt*>(object));
        const auto text = sql ? std::string_view(sql) : std::string_view{};
        ++state.statements;
        if (text.find("metadata_shadow_nodes") != std::string_view::npos) state.shadow = true;
        if (text.find("metadata_nodes") != std::string_view::npos) state.live = true;
        if (!state.shadow) return 0;
        auto& capture = *active_;
        if (capture.mode == Fault::close) file_fault::close_target = state.db;
        if (text == "BEGIN IMMEDIATE" && state.awaiting_ack != 0 && sqlite3_get_autocommit(state.db) != 0) {
            ++state.acknowledged_batches;
            state.awaiting_ack = 0;
        }
        if (text.starts_with("INSERT INTO metadata_shadow_nodes")) {
            ++state.inserts;
            if (capture.mode == Fault::late_insert && state.acknowledged_batches != 0)
                state.interrupt = true;
        }
        if (capture.mode == Fault::late_read && state.acknowledged_batches != 0 &&
            text.starts_with("SELECT node FROM metadata_shadow_nodes")) state.interrupt = true;
        if (capture.mode == Fault::rewalk && text.starts_with("UPDATE metadata_shadow_marks"))
            state.interrupt = true;
        if (capture.mode == Fault::extra && !capture.reached &&
            text == "SELECT count(*) FROM metadata_shadow_nodes") {
            state.in_callback = true;
            capture.reached = sqlite3_exec(state.db, capture.extra_sql.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK;
            state.in_callback = false;
        }
        return 0;
    }
    static int authorize(void* context, int operation, const char* first, const char*, const char*, const char*) noexcept {
        auto& state = *static_cast<State*>(context);
        const auto table = first ? std::string_view(first) : std::string_view{};
        const auto mode = active_->mode;
        if ((operation == SQLITE_INSERT && table == "metadata_shadow_nodes" && mode == Fault::insert) ||
            (operation == SQLITE_READ && table == "metadata_shadow_nodes" && mode == Fault::read)) {
            active_->reached = true;
            return SQLITE_DENY;
        }
        if (operation == SQLITE_TRANSACTION && table == "COMMIT" && state.shadow && mode == Fault::commit) {
            active_->reached = true;
            return SQLITE_DENY;
        }
        return SQLITE_OK;
    }
    static int commit(void* context) noexcept {
        auto& state = *static_cast<State*>(context);
        if (!state.shadow || state.inserts == 0) return 0;
        ++state.commits;
        if (active_->mode == Fault::late_commit && state.commits == 2) {
            active_->reached = true;
            return 1;
        }
        state.awaiting_ack = state.inserts;
        return 0;
    }
    static int progress(void* context) noexcept {
        auto& state = *static_cast<State*>(context);
        if (!state.interrupt) return 0;
        state.interrupt = false;
        active_->reached = true;
        return 1;
    }
    static inline Capture* active_ = nullptr;
    std::array<State, 128> states_{};
    std::size_t used_ = 0;
};

Hash repeated(Byte value) { Hash result{}; result.fill(value); return result; }
template<class T> void little(Bytes& bytes, std::size_t offset, T value) {
    for (std::size_t i = 0; i < sizeof(T); ++i) bytes.at(offset + i) = static_cast<Byte>(value >> (8 * i));
}
template<std::size_t N> void copy(Bytes& bytes, std::size_t offset, const std::array<Byte, N>& value) {
    std::copy(value.begin(), value.end(), bytes.begin() + static_cast<std::ptrdiff_t>(offset));
}
Bytes literal_header(const MetadataShadowHeader& header) {
    Bytes result(520, 0);
    const std::array<Byte, 24> prefix{'C','P','M','D','S','H','0','1',1,0,0,0,8,2,0,0,0,0,0,0,3,0,0,0};
    copy(result, 0, prefix);
    const auto& b = header.binding;
    little(result, 16, b.network);
    copy(result, 24, b.parameters); copy(result, 72, b.genesis);
    little(result, 120, b.arrivals); copy(result, 128, b.anchor); copy(result, 176, b.tip);
    little(result, 224, b.height); copy(result, 232, b.work); copy(result, 296, b.selected_root);
    little(result, 344, b.coins); little(result, 352, b.transaction_ids);
    copy(result, 360, b.entries); copy(result, 408, b.arrival_root); copy(result, 456, b.active);
    little(result, 504, header.nodes); little(result, 512, header.frame_bytes);
    return result;
}
Bytes ordered_node(Byte domain, std::uint64_t ordinal, const Hash& id) {
    Bytes result(57, 0);
    result[0] = domain;
    for (std::size_t i = 0; i < 8; ++i) result[i + 1] = static_cast<Byte>(ordinal >> (56 - 8 * i));
    copy(result, 9, id);
    return result;
}
Bytes file_bytes(const fs::path& path) {
    std::ifstream input(path, std::ios::binary);
    if (!input) throw Error("cannot read shadow fixture");
    return Bytes(std::istreambuf_iterator<char>(input), {});
}
void write_bytes(const fs::path& path, std::span<const Byte> bytes) {
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    output.close();
    require(!output.fail(), "fixture bytes are written completely");
}
struct Frame { Hash id; Bytes bytes; };
std::vector<Frame> frames(const Bytes& bytes) {
    std::vector<Frame> result;
    for (std::size_t offset = 520; offset < bytes.size();) {
        require(bytes.size() - offset >= 52, "fixture frame prefix fits");
        Frame frame;
        std::copy_n(bytes.begin() + static_cast<std::ptrdiff_t>(offset), 48, frame.id.begin());
        std::uint32_t size = 0;
        for (unsigned i = 0; i < 4; ++i) size |= std::uint32_t{bytes[offset + 48 + i]} << (8 * i);
        offset += 52;
        require(size <= bytes.size() - offset, "fixture payload fits");
        frame.bytes.assign(bytes.begin() + static_cast<std::ptrdiff_t>(offset),
                           bytes.begin() + static_cast<std::ptrdiff_t>(offset + size));
        result.push_back(std::move(frame));
        offset += size;
    }
    return result;
}
Bytes artifact(const MetadataShadowBinding& binding, const std::vector<Frame>& nodes, bool sort = true) {
    auto ordered = nodes;
    if (sort) std::ranges::sort(ordered, {}, &Frame::id);
    std::uint64_t size = 0;
    for (const auto& node : ordered) size += 52 + node.bytes.size();
    auto result = literal_header({binding, ordered.size(), size});
    for (const auto& node : ordered) {
        result.insert(result.end(), node.id.begin(), node.id.end());
        append_integer(result, node.bytes.size(), 4);
        result.insert(result.end(), node.bytes.begin(), node.bytes.end());
    }
    return result;
}
Nodes stored_nodes(sqlite3* database) {
    Query query(database, "SELECT hash,node FROM metadata_nodes ORDER BY hash");
    Nodes result;
    while (query.row()) {
        const auto hash = query.bytes(0);
        require(hash.size() == 48, "source SQL key has the expected width");
        Hash id{};
        std::copy(hash.begin(), hash.end(), id.begin());
        require(result.emplace(id, query.bytes(1)).second, "source SQL node key is unique");
    }
    return result;
}
void reachable(const Nodes& nodes, const Hash& root, std::set<Hash>& result) {
    if (is_zero(root)) return;
    const auto& bytes = nodes.at(root);
    require(tagged_hash(NODE_TAG, bytes) == root, "independent oracle authenticates stored node bytes");
    if (!result.insert(root).second) return;
    if (bytes[0] == 1) {
        require(bytes.size() == 147, "independent oracle sees a complete branch");
        Hash left{}, right{};
        std::copy_n(bytes.begin() + 51, 48, left.begin());
        std::copy_n(bytes.begin() + 99, 48, right.begin());
        reachable(nodes, left, result); reachable(nodes, right, result);
    } else require((bytes[0] == 0 && bytes.size() == 349) ||
                   ((bytes[0] == 2 || bytes[0] == 3) && bytes.size() == 57),
                   "independent oracle sees a canonical leaf size");
}

struct Fixture {
    Capture capture;
    std::shared_ptr<ChainMetadataIndex> index = std::make_shared<ChainMetadataIndex>();
    MetadataLeasePtr lease;
    MetadataShadowBinding binding;
    std::vector<AnchoredIndexRecord> records;
    explicit Fixture(std::size_t count = 0, std::size_t height = 0, Hash genesis = {}) {
        ConsensusParams params;
        if (is_zero(genesis)) genesis = block_id(genesis_block(params).header);
        if (count != 0 && height == 0) height = count;
        require(height <= count, "fixture selected height fits arrivals");
        auto preparation = index->prepare(true);
        MetadataSnapshot snapshot;
        index->begin();
        snapshot.active = index->insert_ordered({}, OrderedMetadata::active, 0, genesis, true);
        Hash previous = genesis;
        for (std::size_t i = 0; i < count; ++i) {
            auto header = genesis_block(params).header;
            header.previous = i < height ? previous : genesis;
            header.height = i < height ? i + 1 : 1;
            header.nonce = i + 71;
            header.timestamp += i + 1;
            const auto id = block_id(header);
            records.push_back({id, header, tagged_hash("shadow-fixture-body", id), block_work(header.bits),
                               tagged_hash("shadow-fixture-undo", id), i + 2});
            snapshot.entries = index->insert(snapshot.entries, records.back(), true);
            snapshot.arrivals = index->insert_ordered(snapshot.arrivals, OrderedMetadata::arrival, i, id, true);
            ++snapshot.arrival_count;
            if (i < height) {
                snapshot.active = index->insert_ordered(snapshot.active, OrderedMetadata::active, i + 1, id, true);
                snapshot.active_height = i + 1;
                previous = id;
            }
            if ((i + 1) % 64 == 0 && i + 1 != count) { index->commit(); index->begin(); }
        }
        index->commit();
        lease = index->pin(snapshot, genesis);
        preparation.publish(lease);
        binding.network = params.network;
        binding.parameters = repeated(0x11);
        binding.genesis = genesis;
        binding.arrivals = count;
        binding.anchor = repeated(0x33);
        binding.tip = previous;
        binding.height = height;
        binding.work = records.empty() ? Work{} : records.at(height - 1).work;
        binding.selected_root = height == 0 ? Hash{} : repeated(0x66);
        binding.coins = height;
        binding.transaction_ids = height;
        binding.entries = snapshot.entries;
        binding.arrival_root = snapshot.arrivals;
        binding.active = snapshot.active;
    }
    MetadataShadowReport export_to(const fs::path& path, MetadataShadowLimits limits = LIMITS) {
        auto source = ChainMetadataIndex::shadow(index, lease);
        return export_metadata_shadow(path, binding, source, limits);
    }
    MetadataShadowReport compare(const fs::path& path, MetadataShadowLimits limits = LIMITS) {
        auto source = ChainMetadataIndex::shadow(index, lease);
        return compare_metadata_shadow(path, binding, source, limits);
    }
    void bind_snapshot(const MetadataShadowBinding& next) {
        auto preparation = index->prepare();
        MetadataSnapshot snapshot{next.entries, next.arrival_root, next.active,
                                  static_cast<std::size_t>(next.arrivals), next.height};
        lease = index->pin(snapshot, next.genesis);
        preparation.publish(lease);
        binding = next;
    }
};
void same_registration(const MetadataIndexStats& before, const MetadataIndexStats& after) {
    require(before.live_leases == after.live_leases && before.lease_registrations == after.lease_registrations &&
            before.lease_capacity == after.lease_capacity && before.nodes == after.nodes,
            "shadow operations preserve live leases, registration capacity and source node rows");
}

void header_literals() {
    MetadataShadowHeader value;
    auto& b = value.binding;
    b.network = 0x78563412;
    b.parameters = repeated(0x11); b.genesis = repeated(0x22); b.anchor = repeated(0x33);
    b.tip = repeated(0x44); b.work.fill(0x55); b.selected_root = repeated(0x66);
    b.entries = repeated(0x77); b.arrival_root = repeated(0x88); b.active = repeated(0x99);
    b.arrivals = 0x0102030405060708ULL; b.height = 0x0001020304050607ULL;
    b.coins = 0x01020304050607ULL; b.transaction_ids = 0x08070605040302ULL;
    value.nodes = 0x0102; value.frame_bytes = 0x012345;
    const auto literal = literal_header(value);
    const auto encoded = encode_metadata_shadow_header(value);
    require(std::ranges::equal(literal, encoded), "header matches independently laid out literal fields");
    require(decode_metadata_shadow_header(literal) == value, "literal header decodes all endian and fixed-width fields");
    require(literal[16] == 0x12 && literal[19] == 0x78 && literal[120] == 8 && literal[127] == 1 &&
            literal[504] == 2 && literal[505] == 1 && literal[512] == 0x45 && literal[514] == 1,
            "literal byte positions distinguish little-endian header integers");
    for (const auto size : {std::size_t{0}, std::size_t{519}, std::size_t{521}}) {
        auto bad = literal; bad.resize(size);
        rejects("exact header length", [&] { (void)decode_metadata_shadow_header(bad); });
    }
    for (const auto offset : {0U, 8U, 12U, 20U}) {
        auto bad = literal; bad[offset] ^= 1;
        rejects("fixed header constant", [&] { (void)decode_metadata_shadow_header(bad); });
    }
    for (const auto offset : {120U, 224U, 504U, 512U}) {
        auto bad = literal; little(bad, offset, std::numeric_limits<std::uint64_t>::max());
        rejects("extreme header count or product", [&] { (void)decode_metadata_shadow_header(bad); });
    }
    for (const auto offset : {504U, 512U}) {
        auto bad = literal; little<std::uint64_t>(bad, offset, 0);
        rejects("zero node or byte count", [&] { (void)decode_metadata_shadow_header(bad); });
    }
    for (const auto bytes : {value.nodes * 109 - 1, value.nodes * 401 + 1}) {
        auto bad = literal; little(bad, 512, bytes);
        rejects("frame size arithmetic bounds", [&] { (void)decode_metadata_shadow_header(bad); });
    }
    auto bad = literal;
    little(bad, 224, b.arrivals + 1);
    rejects("height cannot exceed arrivals", [&] { (void)decode_metadata_shadow_header(bad); });
    bad = literal; std::fill_n(bad.begin() + 456, 48, Byte{0});
    rejects("active root cannot be empty", [&] { (void)decode_metadata_shadow_header(bad); });
    Bytes ordered(57, 0xa5);
    const std::array<Byte, 9> ordered_prefix{2,1,2,3,4,5,6,7,8};
    copy(ordered, 0, ordered_prefix);
    auto decoded = metadata_tree::decode_node(tagged_hash(NODE_TAG, ordered), ordered, {});
    require(decoded.ordinal == 0x0102030405060708ULL && decoded.binding == repeated(0xa5) &&
            std::ranges::equal(ordered_prefix, std::span<const Byte>(decoded.key).first(9)),
            "literal ordered frame uses big-endian ordinal bytes independently of header integers");
    std::fill_n(ordered.begin() + 1, 8, Byte{0xff});
    decoded = metadata_tree::decode_node(tagged_hash(NODE_TAG, ordered), ordered, {});
    require(decoded.ordinal == std::numeric_limits<std::uint64_t>::max(),
            "ordered leaf decoder preserves the maximum unsigned ordinal without signed conversion");
}

void genesis_literal() {
    Fixture fixture(0, 0, repeated(0x22));
    const auto payload = ordered_node(3, 0, repeated(0x22));
    require(payload.size() == 57 && payload[0] == 3 && payload[8] == 0 && payload[9] == 0x22,
            "literal genesis frame has its independently specified domain, ordinal and identifier");
    const Frame node{tagged_hash(NODE_TAG, payload), payload};
    require(fixture.binding.active == node.id, "literal genesis node matches the independently built live tree");
    TemporaryDirectory directory;
    const auto path = directory.path / "literal.bin";
    const auto literal = artifact(fixture.binding, {node});
    require(literal.size() == 629 && literal[568] == 57 && literal[569] == 0 && literal[572] == 3,
            "literal file fixes the 520-byte header and little-endian 57-byte frame length");
    write_bytes(path, literal);
    const auto before = fixture.index->stats();
    require(fixture.compare(path) == MetadataShadowReport{1, 109}, "literal genesis file imports without an encoder round trip");
    require(fixture.export_to(directory.path / "export.bin") == MetadataShadowReport{1, 109} &&
            file_bytes(directory.path / "export.bin") == literal, "genesis export equals the literal complete artifact");
    same_registration(before, fixture.index->stats());
}

void complete_snapshot_and_sessions() {
    Fixture fixture(12, 7);
    TemporaryDirectory directory;
    // Leave a committed but unpublished path in the shared live workspace. The
    // artifact must contain the selected lease's union, not the whole SQL table.
    {
        auto preparation = fixture.index->prepare();
        auto abandoned = fixture.lease->snapshot();
        auto record = fixture.records.front();
        record.header.nonce += 2000;
        record.id = block_id(record.header);
        fixture.index->begin();
        abandoned.entries = fixture.index->insert(abandoned.entries, record);
        abandoned.arrivals = fixture.index->insert_ordered(abandoned.arrivals, OrderedMetadata::arrival,
                                                          abandoned.arrival_count++, record.id);
        fixture.index->commit();
        const auto unpublished = fixture.index->pin(abandoned, fixture.binding.genesis);
        require(unpublished->snapshot() != fixture.lease->snapshot(), "fixture creates a distinct unpublished generation");
    }
    const auto stored = stored_nodes(fixture.capture.live().db);
    std::set<Hash> expected;
    for (const auto& root : {fixture.binding.entries, fixture.binding.arrival_root, fixture.binding.active})
        reachable(stored, root, expected);
    require(expected.size() < stored.size(), "oracle contains fewer nodes than live scratch retention");
    const auto before = fixture.index->stats();
    const auto snapshot = fixture.index->published();
    const auto report = fixture.export_to(directory.path / "first.bin");
    const auto first = file_bytes(directory.path / "first.bin");
    const auto emitted = frames(first);
    require(report.nodes == expected.size() && emitted.size() == expected.size() &&
            report.frame_bytes + 520 == first.size(), "export reports the exact independently enumerated union");
    Hash previous{};
    for (const auto& node : emitted) {
        require(expected.erase(node.id) == 1 && stored.at(node.id) == node.bytes && previous < node.id,
                "each sorted frame is one exact reachable live node");
        previous = node.id;
    }
    require(expected.empty(), "export exhausts the independent reachable-node oracle");
    require(fixture.export_to(directory.path / "second.bin") == report &&
            file_bytes(directory.path / "second.bin") == first, "repeat export is byte deterministic");
    require(fixture.compare(directory.path / "first.bin") == report, "populated snapshot compares all three complete domains");
    {
        auto source = ChainMetadataIndex::shadow(fixture.index, fixture.lease);
        auto moved = std::move(source);
        rejects("moved-from source session", [&] { (void)source.snapshot(); });
        require(moved.snapshot() == snapshot && moved.genesis() == fixture.binding.genesis,
                "moved session preserves the exact captured descriptor");
        const auto queries = fixture.capture.live().statements;
        rejects("nested shadow session", [&] { (void)ChainMetadataIndex::shadow(fixture.index, fixture.lease); });
        rejects("ordinary lookup while shadowing", [&] { (void)fixture.index->find(fixture.lease, fixture.records[0].id); });
        rejects("preparation while shadowing", [&] { (void)fixture.index->prepare(); });
        rejects("collection while shadowing", [&] { (void)fixture.index->collect(); });
        rejects("statistics while shadowing", [&] { (void)fixture.index->stats(); });
        require(fixture.index->published() == snapshot && fixture.capture.live().statements == queries,
                "healthy reentry refusals issue no source SQL and leave scalar publication readable");
        rejects("caller failure during source walk", [&] {
            moved.visit_nodes([](const Hash&, std::span<const Byte>) { throw Error("caller rejected node"); });
        }, "caller rejected");
        bool allocation_reached = false;
        try {
            moved.visit_entries([&](const AnchoredIndexRecord&) { allocation_reached = true; throw std::bad_alloc(); });
        } catch (const std::bad_alloc&) { require(allocation_reached, "ordinary callback allocation failure keeps its type"); }
        require(allocation_reached, "entry callback allocation fault was reached");
        std::size_t entries = 0;
        std::set<Hash> actual;
        moved.visit_entries([&](const AnchoredIndexRecord& value) { ++entries; actual.insert(value.id); });
        require(entries == fixture.records.size() && actual.size() == entries,
                "caller failures leave a complete source entry traversal usable");
        for (const auto& record : fixture.records) {
            const auto found = moved.find(record.id);
            require(found && found->id == record.id && encode_header(found->header) == encode_header(record.header) &&
                    found->body_hash == record.body_hash && found->work == record.work &&
                    found->undo_hash == record.undo_hash && found->undo_items == record.undo_items,
                    "source lookup preserves every owned record field");
        }
        require(!moved.find(repeated(0xff)), "source lookup authenticates an absent entry");
        for (const auto domain : {OrderedMetadata::arrival, OrderedMetadata::active}) {
            std::uint64_t next = 0;
            moved.visit_ordered(domain, [&](std::uint64_t ordinal, const Hash& id) {
                require(ordinal == next++, "source ordered traversal has no gap or duplicate ordinal");
                const auto expected_id = domain == OrderedMetadata::active && ordinal == 0
                    ? fixture.binding.genesis : fixture.records.at(static_cast<std::size_t>(ordinal -
                        (domain == OrderedMetadata::active ? 1 : 0))).id;
                require(id == expected_id, "source ordered traversal matches each independently retained record");
            });
            require(next == (domain == OrderedMetadata::arrival ? fixture.binding.arrivals : fixture.binding.height + 1),
                    "source ordered traversal reaches its exact final count");
        }
    }
    same_registration(before, fixture.index->stats());
    require(fixture.index->published() == snapshot, "source descriptor is unchanged after all session operations");
    {
        auto source = ChainMetadataIndex::shadow(fixture.index, fixture.lease);
        const auto queries = fixture.capture.live().statements;
        {
            allocation_fault::Scope fail(0);
            auto moved = std::move(source);
        }
        require(fixture.capture.live().statements == queries, "session move and destruction perform no SQL or C++ allocation");
    }
    same_registration(before, fixture.index->stats());
    const auto old = fixture.lease;
    {
        auto preparation = fixture.index->prepare();
        auto changed = old->snapshot();
        auto record = fixture.records.back();
        record.header.nonce += 4000; record.id = block_id(record.header);
        fixture.index->begin();
        changed.entries = fixture.index->insert(changed.entries, record);
        changed.arrivals = fixture.index->insert_ordered(changed.arrivals, OrderedMetadata::arrival,
                                                        changed.arrival_count++, record.id);
        fixture.index->commit();
        fixture.lease = fixture.index->pin(changed, fixture.binding.genesis);
        preparation.publish(fixture.lease);
    }
    rejects("same-tip older generation cannot source a shadow", [&] { (void)ChainMetadataIndex::shadow(fixture.index, old); });
    require(fixture.index->published().active == old->snapshot().active,
            "stale-generation fixture preserves the same selected active root");
    fixture.index->require_usable();
}

void limits_and_file_types() {
    Fixture fixture(3);
    TemporaryDirectory directory;
    const auto valid = directory.path / "valid.bin";
    const auto report = fixture.export_to(valid);
    const auto data = file_bytes(valid);
    const MetadataShadowLimits exact{report.nodes, data.size()};
    require(fixture.compare(valid, exact) == report, "exact artifact budgets are inclusive");
    const auto before = fixture.index->stats();
    for (const auto limits : {MetadataShadowLimits{0, data.size()}, MetadataShadowLimits{report.nodes, 0},
                             MetadataShadowLimits{report.nodes - 1, data.size()},
                             MetadataShadowLimits{report.nodes, data.size() - 1}}) {
        rejects("import caller budget", [&] { (void)fixture.compare(valid, limits); });
        const auto output = directory.path / "budget.bin";
        rejects("export caller budget", [&] { (void)fixture.export_to(output, limits); });
        require(!fs::exists(output), "budget refusal creates no output artifact");
    }
    rejects("exclusive output refuses replacement", [&] { (void)fixture.export_to(valid); });
    require(file_bytes(valid) == data, "exclusive-open refusal preserves the existing file byte for byte");
    rejects("output directory", [&] { (void)fixture.export_to(directory.path); });
    rejects("input directory", [&] { (void)fixture.compare(directory.path); });
    const auto link = directory.path / "link.bin";
    fs::create_symlink(valid, link);
    rejects("input symlink", [&] { (void)fixture.compare(link); });
    rejects("output symlink", [&] { (void)fixture.export_to(link); });
    auto nul_name = valid.native(); nul_name.push_back('\0'); nul_name += "suffix";
    rejects("embedded NUL input path", [&] { (void)fixture.compare(fs::path(nul_name)); });
    rejects("embedded NUL output path", [&] { (void)fixture.export_to(fs::path(nul_name)); });
    const auto fifo = directory.path / "fifo";
    require(::mkfifo(fifo.c_str(), 0600) == 0, "nonregular input fixture exists");
    rejects("nonblocking FIFO input", [&] { (void)fixture.compare(fifo); });
    same_registration(before, fixture.index->stats());
    const auto opens = fixture.capture.opened_count();
    auto source = ChainMetadataIndex::shadow(fixture.index, fixture.lease);
    auto wrong = fixture.binding; ++wrong.arrivals;
    rejects("wrong source snapshot before scratch or file", [&] {
        (void)export_metadata_shadow(directory.path / "wrong.bin", wrong, source, LIMITS);
    });
    require(!fs::exists(directory.path / "wrong.bin") && fixture.capture.opened_count() == opens,
            "source mismatch performs no scratch open or output creation");
}

void malformed_frames() {
    Fixture fixture(3);
    TemporaryDirectory directory;
    const auto path = directory.path / "valid.bin";
    fixture.export_to(path);
    const auto original = file_bytes(path);
    const auto original_frames = frames(original);
    const auto before = fixture.index->stats();
    const auto rejected = [&](Bytes data, std::string_view reason = {}) {
        const auto bad = directory.path / "bad.bin";
        write_bytes(bad, data);
        rejects("malformed shadow artifact", [&] { (void)fixture.compare(bad); }, reason);
        fixture.index->require_usable();
    };
    for (const auto length : {std::size_t{0}, std::size_t{519}, original.size() - 1}) {
        auto bad = original; bad.resize(length); rejected(std::move(bad));
    }
    auto bad = original; bad.push_back(0); rejected(std::move(bad));
    bad = original; bad[24] ^= 1; rejected(std::move(bad), "captured binding");
    bad = original; std::fill_n(bad.begin() + 520, 48, Byte{0}); rejected(std::move(bad), "strictly ordered");
    bad = original; bad[572] ^= 0x80; rejected(std::move(bad), "content hash");
    bad = original; little<std::uint32_t>(bad, 568, 58); rejected(std::move(bad), "frame length");
    auto changed = original_frames;
    std::reverse(changed.begin(), changed.end()); rejected(artifact(fixture.binding, changed, false), "strictly ordered");
    changed = original_frames; changed[1] = changed[0];
    rejected(artifact(fixture.binding, changed, false), "strictly ordered");
    changed = original_frames; changed.erase(changed.begin());
    rejected(artifact(fixture.binding, changed), "missing");
    changed = original_frames;
    auto orphan = ordered_node(3, 99, repeated(0xdd));
    changed.push_back({tagged_hash(NODE_TAG, orphan), orphan});
    rejected(artifact(fixture.binding, changed), "frame counts");
    same_registration(before, fixture.index->stats());
    require(fixture.compare(path).nodes == original_frames.size(), "every malformed input leaves a fresh valid import usable");
}

/** Private component fixtures may publish a deliberately malformed descriptor
 * so isolated structural checks are reached before the live source is read.
 * The owning Node bridge never accepts such a descriptor from an artifact.
 */
void structural_rejections() {
    Fixture fixture(1);
    TemporaryDirectory directory;
    const auto valid = directory.path / "valid.bin";
    fixture.export_to(valid);
    const auto nodes = frames(file_bytes(valid));
    const auto original = fixture.binding;
    const auto reject_graph = [&](MetadataShadowBinding binding, std::vector<Frame> changed,
                                  std::string_view reason) {
        fixture.bind_snapshot(binding);
        const auto before = fixture.index->stats();
        const auto live_queries = fixture.capture.live().statements;
        const auto path = directory.path / "graph.bin";
        write_bytes(path, artifact(binding, changed));
        rejects("isolated malformed metadata graph", [&] { (void)fixture.compare(path); }, reason);
        require(fixture.capture.live().statements == live_queries,
                "isolated graph failure precedes all live source tree reads");
        fixture.index->require_usable();
        same_registration(before, fixture.index->stats());
        fixture.bind_snapshot(original);
    };
    const auto replace_root = [&](const Hash& root, Bytes replacement, std::string_view reason) {
        auto changed = nodes;
        const auto at = std::find_if(changed.begin(), changed.end(), [&](const Frame& node) { return node.id == root; });
        require(at != changed.end(), "structural fixture finds the intended root frame");
        at->bytes = std::move(replacement);
        at->id = tagged_hash(NODE_TAG, at->bytes);
        auto binding = original;
        if (root == binding.entries) binding.entries = at->id;
        else if (root == binding.arrival_root) binding.arrival_root = at->id;
        else if (root == binding.active) binding.active = at->id;
        else throw Error("unknown structural fixture root");
        reject_graph(binding, std::move(changed), reason);
    };
    replace_root(original.entries, ordered_node(2, 0, repeated(0xcc)), "leaf domain");
    replace_root(original.arrival_root, ordered_node(2, 1, fixture.records[0].id), "ordinal");
    replace_root(original.arrival_root, ordered_node(2, 0, Hash{}), "empty identity");
    const auto active = std::find_if(nodes.begin(), nodes.end(), [&](const Frame& node) { return node.id == original.active; });
    require(active != nodes.end() && active->bytes[0] == 1 && active->bytes.size() == 147,
            "prefix fixtures start from a valid two-leaf active branch");
    auto branch = active->bytes;
    for (std::size_t i = 0; i < 48; ++i) std::swap(branch[51 + i], branch[99 + i]);
    replace_root(original.active, branch, "authenticated prefix");
    branch = active->bytes; branch[50] |= 1;
    replace_root(original.active, branch, "authenticated metadata branch");
    branch = active->bytes; branch[1] = 0x80; branch[2] = 1;
    replace_root(original.active, branch, "authenticated metadata branch");
    branch = active->bytes; std::copy_n(branch.begin() + 51, 48, branch.begin() + 99);
    replace_root(original.active, branch, "authenticated metadata branch");
    const auto entry = std::find_if(nodes.begin(), nodes.end(), [&](const Frame& node) { return node.id == original.entries; });
    require(entry != nodes.end() && entry->bytes.size() == 349, "entry corruption starts from a canonical entry leaf");
    auto leaf = entry->bytes; leaf[1] ^= 1;
    replace_root(original.entries, leaf, "authenticated metadata leaf");
    leaf = entry->bytes; leaf[0] = 9;
    replace_root(original.entries, leaf, "node encoding");
    auto binding = original; ++binding.arrivals;
    reject_graph(binding, nodes, "incomplete");
    binding = original; binding.genesis = repeated(0xab);
    reject_graph(binding, nodes, "genesis");
    binding = original; binding.height = 0; binding.tip = binding.genesis;
    reject_graph(binding, nodes, "frame counts");
    require(fixture.compare(valid).nodes == nodes.size(), "structural refusals leave the original complete snapshot usable");
}

void isolated_workspace_failures() {
    Fixture fixture(96, 81);
    TemporaryDirectory directory;
    const auto valid = directory.path / "valid.bin";
    const auto report = fixture.export_to(valid);
    require(report.nodes > 512, "late-failure fixture requires more than two complete node batches");
    const auto before = fixture.index->stats();
    const auto published = fixture.index->published();
    const auto original_rows = stored_nodes(fixture.capture.live().db);
    auto extra = ordered_node(3, 1000, repeated(0xef));
    fixture.capture.extra_sql = "INSERT INTO metadata_shadow_nodes VALUES(" +
        blob(tagged_hash(NODE_TAG, extra)) + "," + blob(extra) + ")";
    std::size_t attempt = 0;
    for (const auto fault : {Fault::insert, Fault::read, Fault::commit, Fault::late_insert, Fault::late_read,
                             Fault::late_commit, Fault::rewalk, Fault::extra
#ifdef __linux__
                             , Fault::close
#endif
                             }) {
        for (const bool exporting : {false, true}) {
            fixture.capture.set_fault(fault);
            const auto output = directory.path / ("failed-" + std::to_string(attempt++) + ".bin");
            rejects("isolated scratch failure", [&] {
                if (exporting) (void)fixture.export_to(output);
                else (void)fixture.compare(valid);
            });
            const auto& captured = fixture.capture.last_shadow();
            require(fixture.capture.reached || (fault == Fault::close && file_fault::close_reached),
                    "the selected scratch failure was reached in a real shadow connection");
            require(captured.closed && !captured.db, "failed isolated attempt closes its actual scratch connection");
            if (fault == Fault::late_insert || fault == Fault::late_read || fault == Fault::late_commit)
                require(captured.inserts > 256 && captured.acknowledged_batches != 0,
                        "late failure occurs after an acknowledged 256-node transaction and a later write");
            fixture.capture.set_fault(Fault::none);
            fixture.index->require_usable();
            require(fixture.index->published() == published && stored_nodes(fixture.capture.live().db) == original_rows,
                    "isolated SQL, commit and close failures preserve every live node and root");
            same_registration(before, fixture.index->stats());
            require(fixture.compare(valid) == report, "a fresh import succeeds immediately after isolated failure");
        }
    }
    const auto allocated_output = directory.path / "allocation.bin";
    bool refused = false;
    {
        auto source = ChainMetadataIndex::shadow(fixture.index, fixture.lease);
        try {
            allocation_fault::Scope fail(0);
            (void)export_metadata_shadow(allocated_output, fixture.binding, source, LIMITS);
        } catch (const std::bad_alloc&) { refused = true; }
        require(refused, "ordinary C++ allocation failure is preserved outside live corruption handling");
        std::size_t entries = 0;
        source.visit_entries([&](const AnchoredIndexRecord&) { ++entries; });
        require(entries == fixture.records.size(), "source session remains usable after shadow allocation failure");
    }
    require(!fs::exists(allocated_output), "pre-output allocation failure leaves no artifact");
    same_registration(before, fixture.index->stats());
    require(fixture.compare(valid) == report, "ordinary allocation failure permits immediate fresh retry");
}

void file_failures() {
#ifdef __linux__
    Fixture fixture(7);
    TemporaryDirectory directory;
    const auto valid = directory.path / "valid.bin";
    const auto report = fixture.export_to(valid);
    const auto expected = file_bytes(valid);
    const auto before = fixture.index->stats();
    struct Scope {
        explicit Scope(file_fault::Mode value) {
            file_fault::mode = value;
            file_fault::target = nullptr;
            file_fault::reached = false;
            file_fault::file_synced = false;
            file_fault::reads = 0;
        }
        ~Scope() { file_fault::mode = file_fault::Mode::none; file_fault::target = nullptr; }
    };
    std::size_t attempt = 0;
    for (const auto mode : {file_fault::Mode::write, file_fault::Mode::flush, file_fault::Mode::close}) {
        const auto output = directory.path / ("io-" + std::to_string(attempt++) + ".bin");
        {
            Scope failure(mode);
            rejects("checked file output failure", [&] { (void)fixture.export_to(output); });
            require(file_fault::reached && !file_fault::target, "file write, flush or close failure is reached and stream is closed");
        }
        fixture.index->require_usable();
        same_registration(before, fixture.index->stats());
        require(fixture.compare(valid) == report, "file output failure preserves a usable source and fresh importer");
    }
    for (const auto mode : {file_fault::Mode::read, file_fault::Mode::close}) {
        {
            Scope failure(mode);
            rejects("checked file input failure", [&] { (void)fixture.compare(valid); });
            require(file_fault::reached && !file_fault::target, "file read or input-close failure is reached and stream is closed");
        }
        fixture.index->require_usable();
        same_registration(before, fixture.index->stats());
        require(fixture.compare(valid) == report, "file input failure permits a fresh complete comparison");
    }
    for (const auto mode : {file_fault::Mode::file_sync, file_fault::Mode::directory_sync}) {
        const auto output = directory.path / ("sync-" + std::to_string(attempt++) + ".bin");
        {
            auto source = ChainMetadataIndex::shadow(fixture.index, fixture.lease);
            Scope failure(mode);
            rejects("checked durable export failure", [&] {
                (void)export_metadata_shadow(output, fixture.binding, source, LIMITS, true);
            });
            require(file_fault::reached && !file_fault::target,
                    "file or directory synchronization failed and the stream closed");
        }
        fixture.index->require_usable();
        same_registration(before, fixture.index->stats());
        require(fixture.compare(valid) == report && file_bytes(valid) == expected,
                "failed durable export preserves source and previous artifact");
    }
    const auto short_write = directory.path / "short-write.bin";
    {
        Scope partial(file_fault::Mode::short_write);
        require(fixture.export_to(short_write) == report && file_fault::reached && !file_fault::target,
                "streaming output retries a reached short write and closes successfully");
    }
    require(file_bytes(short_write) == expected && fixture.compare(short_write) == report,
            "short-write retry preserves every canonical artifact byte");
    same_registration(before, fixture.index->stats());
#endif
}

} // namespace

int main() {
    try {
        header_literals();
        genesis_literal();
        complete_snapshot_and_sessions();
        limits_and_file_types();
        malformed_frames();
        structural_rejections();
        isolated_workspace_failures();
        file_failures();
        std::cout << "restart metadata shadow tests: " << checks << " checks\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
