// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once

#include <sqlite3.h>
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <new>
#include <stdexcept>
#include <type_traits>

namespace private_index_vfs {

enum Category : std::size_t {
    temporary_database, rollback_journal, wal, main_database,
    temporary_and_journal, all_tracked, category_count
};
inline constexpr std::array<const char*, category_count> category_names{
    "temporary_database", "rollback_journal", "wal", "main_database", "temporary_and_journal", "all_tracked"
};
struct Current {
    std::array<std::uint64_t, category_count> bytes{};
    std::uint64_t tracked_files = 0, persisted_closed_files = 0;
};
struct Sample {
    Current before, after;
    std::array<std::uint64_t, category_count> peak{};
    std::uint64_t observer_size_queries = 0;
};

/**
 * Observe logical extents at the VFS boundary in this single-threaded benchmark.
 * The tracker never allocates in a callback or changes a returned SQLite status.
 * A failed observation invalidates the run; it is not treated as a zero extent.
 *
 * Named files remain accounted after their last handle closes. In particular,
 * closing a PERSIST journal does not delete it. Deleted but still-open files
 * retain their extent until the last handle closes. The benchmark creates its
 * database directory after installing this observer and admits no other writer.
 * RAM journals and shared-memory regions do not pass through xOpen and are not
 * included. This is not a measure of filesystem allocation or device traffic.
 */
class Observer {
public:
    static constexpr std::size_t max_files = 256, max_path_bytes = 4096;
    static constexpr const char* name = "cupid-private-index-extents";

    Observer() {
        base_ = sqlite3_vfs_find(nullptr);
        if (!base_ || base_->iVersion < 1 || base_->iVersion > 3 || base_->szOsFile <= 0 ||
            base_->mxPathname < 0 || static_cast<std::size_t>(base_->mxPathname) + 13 > max_path_bytes ||
            file_offset > static_cast<std::size_t>(std::numeric_limits<int>::max() - base_->szOsFile) ||
            sqlite3_vfs_find(name)) throw std::runtime_error("unsupported benchmark VFS configuration");
        vfs_.iVersion = base_->iVersion;
        vfs_.szOsFile = static_cast<int>(file_offset) + base_->szOsFile;
        vfs_.mxPathname = base_->mxPathname;
        vfs_.zName = name;
        vfs_.pAppData = this;
        vfs_.xOpen = base_->xOpen ? open : nullptr;
        vfs_.xDelete = base_->xDelete ? remove : nullptr;
        vfs_.xAccess = base_->xAccess ? access : nullptr;
        vfs_.xFullPathname = base_->xFullPathname ? full_path : nullptr;
        vfs_.xDlOpen = base_->xDlOpen ? dl_open : nullptr;
        vfs_.xDlError = base_->xDlError ? dl_error : nullptr;
        vfs_.xDlSym = base_->xDlSym ? dl_symbol : nullptr;
        vfs_.xDlClose = base_->xDlClose ? dl_close : nullptr;
        vfs_.xRandomness = base_->xRandomness ? randomness : nullptr;
        vfs_.xSleep = base_->xSleep ? sleep : nullptr;
        vfs_.xCurrentTime = base_->xCurrentTime ? current_time : nullptr;
        vfs_.xGetLastError = base_->xGetLastError ? last_error : nullptr;
        if (base_->iVersion >= 2) vfs_.xCurrentTimeInt64 = base_->xCurrentTimeInt64 ? current_time_int64 : nullptr;
        if (base_->iVersion >= 3) {
            vfs_.xSetSystemCall = base_->xSetSystemCall ? set_system_call : nullptr;
            vfs_.xGetSystemCall = base_->xGetSystemCall ? get_system_call : nullptr;
            vfs_.xNextSystemCall = base_->xNextSystemCall ? next_system_call : nullptr;
        }
        if (sqlite3_vfs_register(&vfs_, 1) != SQLITE_OK) throw std::runtime_error("cannot register benchmark VFS observer");
    }
    Observer(const Observer&) = delete;
    Observer& operator=(const Observer&) = delete;
    ~Observer() {
        sqlite3_vfs_unregister(&vfs_);
        sqlite3_vfs_register(base_, 1);
    }
    sqlite3_vfs* interface() noexcept { return &vfs_; }
    const sqlite3_vfs* underlying() const noexcept { return base_; }
    void require_healthy() const {
        if (failure_) throw std::runtime_error(failure_);
    }
    Current current() const noexcept {
        Current result;
        result.bytes = totals_;
        for (const auto& record : records_) if (record.used) {
            ++result.tracked_files;
            if (record.references == 0 && record.linked) ++result.persisted_closed_files;
        }
        return result;
    }
    void begin() {
        require_healthy();
        if (measuring_) throw std::runtime_error("overlapping VFS measurement windows");
        sample_ = {};
        sample_.before = current();
        sample_.peak = totals_;
        measuring_ = true;
    }
    Sample finish() noexcept {
        if (!measuring_) fail("VFS measurement window was not started");
        sample_.after = current();
        measuring_ = false;
        return sample_;
    }

private:
    struct Record {
        std::array<char, max_path_bytes> path{};
        std::uint64_t extent = 0;
        std::uint32_t references = 0;
        Category category = main_database;
        bool used = false, linked = false;
    };
    struct File {
        sqlite3_file public_file{};
        sqlite3_file* real = nullptr;
        Observer* owner = nullptr;
        Record* record = nullptr;
        sqlite3_io_methods methods{};
        bool delete_on_close = false;
    };
    static_assert(std::is_standard_layout_v<File> && alignof(File) <= alignof(sqlite3_int64));
    // SQLite supplies the underlying allocation. A multiple of max_align_t
    // preserves its alignment for the platform's original sqlite3_file payload.
    static constexpr std::size_t file_offset =
        ((sizeof(File) + alignof(std::max_align_t) - 1) / alignof(std::max_align_t)) * alignof(std::max_align_t);

    sqlite3_vfs* base_ = nullptr;
    sqlite3_vfs vfs_{};
    std::array<Record, max_files> records_{};
    std::array<std::uint64_t, category_count> totals_{};
    Sample sample_{};
    const char* failure_ = nullptr;
    bool measuring_ = false;

    static Observer& observer(sqlite3_vfs* vfs) noexcept { return *static_cast<Observer*>(vfs->pAppData); }
    static File& wrapped(sqlite3_file* file) noexcept { return *reinterpret_cast<File*>(file); }
    void fail(const char* reason) noexcept { if (!failure_) failure_ = reason; }
    static bool path_equal(const Record& record, const char* path) noexcept {
        return record.used && record.linked && path && std::strcmp(record.path.data(), path) == 0;
    }
    std::uint64_t sum(std::uint64_t first, std::uint64_t second) noexcept {
        if (first > std::numeric_limits<std::uint64_t>::max() - second) {
            fail("VFS logical-extent sum overflow");
            return 0;
        }
        return first + second;
    }
    void extent(Record& record, std::uint64_t bytes) noexcept {
        auto& category = totals_[record.category];
        if (category < record.extent) { fail("VFS logical-extent accounting underflow"); return; }
        category = sum(category - record.extent, bytes);
        record.extent = bytes;
        totals_[temporary_and_journal] = sum(totals_[temporary_database], totals_[rollback_journal]);
        totals_[all_tracked] = sum(sum(totals_[temporary_and_journal], totals_[wal]), totals_[main_database]);
        if (measuring_) for (std::size_t index = 0; index < category_count; ++index)
            sample_.peak[index] = std::max(sample_.peak[index], totals_[index]);
    }
    void retire(Record& record) noexcept {
        extent(record, 0);
        record.used = false;
        record.linked = false;
        record.references = 0;
        record.path[0] = '\0';
    }
    Category classify(int flags, const char* path) noexcept {
        constexpr int kinds = SQLITE_OPEN_MAIN_DB | SQLITE_OPEN_TEMP_DB | SQLITE_OPEN_TRANSIENT_DB |
            SQLITE_OPEN_MAIN_JOURNAL | SQLITE_OPEN_TEMP_JOURNAL | SQLITE_OPEN_SUBJOURNAL |
            SQLITE_OPEN_SUPER_JOURNAL | SQLITE_OPEN_WAL;
        const auto kind = static_cast<unsigned>(flags & kinds);
        if (!kind || (kind & (kind - 1)) != 0) fail("unrecognized SQLite VFS file classification");
        if (flags & (SQLITE_OPEN_MAIN_JOURNAL | SQLITE_OPEN_TEMP_JOURNAL | SQLITE_OPEN_SUBJOURNAL | SQLITE_OPEN_SUPER_JOURNAL))
            return rollback_journal;
        if (flags & SQLITE_OPEN_WAL) return wal;
        if (!path || (flags & (SQLITE_OPEN_TEMP_DB | SQLITE_OPEN_TRANSIENT_DB | SQLITE_OPEN_DELETEONCLOSE)))
            return temporary_database;
        return main_database;
    }
    Record* attach(int flags, const char* path) noexcept {
        const auto category = classify(flags, path);
        // A platform VFS may unlink a named DELETEONCLOSE file inside xOpen.
        // Its visible name cannot then identify a later same-name creation.
        if (path && (flags & SQLITE_OPEN_DELETEONCLOSE)) {
            fail("named DELETEONCLOSE files are outside VFS observer coverage");
            return nullptr;
        }
        std::size_t length = 0;
        if (path) {
            while (length < max_path_bytes && path[length] != '\0') ++length;
            if (length == max_path_bytes) { fail("VFS path exceeds fixed observer storage"); return nullptr; }
            for (auto& record : records_) if (path_equal(record, path)) {
                if (record.category != category || record.references == std::numeric_limits<std::uint32_t>::max()) {
                    fail("VFS filename changed category or exceeded handle capacity");
                    return nullptr;
                }
                ++record.references;
                return &record;
            }
        } else if (!(flags & SQLITE_OPEN_DELETEONCLOSE)) fail("unnamed VFS file lacks DELETEONCLOSE");
        for (auto& record : records_) if (!record.used) {
            record.extent = 0;
            record.references = 1;
            record.category = category;
            record.used = true;
            record.linked = path != nullptr;
            if (path) std::memcpy(record.path.data(), path, length + 1);
            else record.path[0] = '\0';
            return &record;
        }
        fail("VFS fixed file-record capacity exceeded");
        return nullptr;
    }
    void observed_size(File& file, int result, sqlite3_int64 bytes) noexcept {
        if (result != SQLITE_OK || bytes < 0) { fail("cannot observe underlying VFS logical extent"); return; }
        if (file.record) extent(*file.record, static_cast<std::uint64_t>(bytes));
    }
    void refresh(File& file) noexcept {
        if (!file.real->pMethods || !file.real->pMethods->xFileSize) {
            fail("underlying VFS has no file-size method");
            return;
        }
        if (measuring_) {
            if (sample_.observer_size_queries == std::numeric_limits<std::uint64_t>::max()) fail("VFS observation counter overflow");
            else ++sample_.observer_size_queries;
        }
        sqlite3_int64 bytes = -1;
        const auto result = file.real->pMethods->xFileSize(file.real, &bytes);
        observed_size(file, result, bytes);
    }
    static void install_methods(File& file) noexcept {
        const auto* methods = file.real->pMethods;
        // An unknown interface cannot be forwarded safely with these headers.
        // Stop the benchmark rather than silently downgrade SQLite capabilities.
        if (methods->iVersion < 1 || methods->iVersion > 3) {
            std::fputs("benchmark VFS observer: unsupported file-method version\n", stderr);
            std::abort();
        }
        auto& out = file.methods;
        out.iVersion = methods->iVersion;
        out.xClose = methods->xClose ? close : nullptr;
        out.xRead = methods->xRead ? read : nullptr;
        out.xWrite = methods->xWrite ? write : nullptr;
        out.xTruncate = methods->xTruncate ? truncate : nullptr;
        out.xSync = methods->xSync ? sync : nullptr;
        out.xFileSize = methods->xFileSize ? file_size : nullptr;
        out.xLock = methods->xLock ? lock : nullptr;
        out.xUnlock = methods->xUnlock ? unlock : nullptr;
        out.xCheckReservedLock = methods->xCheckReservedLock ? reserved : nullptr;
        out.xFileControl = methods->xFileControl ? control : nullptr;
        out.xSectorSize = methods->xSectorSize ? sector_size : nullptr;
        out.xDeviceCharacteristics = methods->xDeviceCharacteristics ? characteristics : nullptr;
        if (methods->iVersion >= 2) {
            out.xShmMap = methods->xShmMap ? shm_map : nullptr;
            out.xShmLock = methods->xShmLock ? shm_lock : nullptr;
            out.xShmBarrier = methods->xShmBarrier ? shm_barrier : nullptr;
            out.xShmUnmap = methods->xShmUnmap ? shm_unmap : nullptr;
        }
        if (methods->iVersion >= 3) {
            out.xFetch = methods->xFetch ? fetch : nullptr;
            out.xUnfetch = methods->xUnfetch ? unfetch : nullptr;
        }
        file.public_file.pMethods = &out;
    }
    static int open(sqlite3_vfs* vfs, sqlite3_filename path, sqlite3_file* storage, int flags, int* output) noexcept {
        auto& owner = observer(vfs);
        auto* file = ::new (static_cast<void*>(storage)) File{};
        file->owner = &owner;
        file->real = reinterpret_cast<sqlite3_file*>(reinterpret_cast<unsigned char*>(storage) + file_offset);
        file->real->pMethods = nullptr;
        file->delete_on_close = (flags & SQLITE_OPEN_DELETEONCLOSE) != 0;
        // sqlite3_filename can carry URI metadata. Forward the original pointer;
        // only the visible name is copied into the observer's lifetime map.
        const auto result = owner.base_->xOpen(owner.base_, path, file->real, flags, output);
        if (file->real->pMethods) install_methods(*file);
        if (result == SQLITE_OK && file->real->pMethods) {
            file->record = owner.attach(flags, path);
            owner.refresh(*file);
        } else owner.fail("underlying VFS file open failed or omitted its methods");
        return result;
    }
    static int close(sqlite3_file* storage) noexcept {
        auto& file = wrapped(storage);
        file.owner->refresh(file);
        const auto result = file.real->pMethods->xClose(file.real);
        if (result != SQLITE_OK) file.owner->fail("underlying VFS close failed; file lifetime is uncertain");
        if (file.record) {
            auto& record = *file.record;
            if (!record.references) file.owner->fail("VFS handle count underflow");
            else --record.references;
            if (result == SQLITE_OK && file.delete_on_close) record.linked = false;
            if (result == SQLITE_OK && !record.linked && !record.references) file.owner->retire(record);
        }
        file.public_file.pMethods = nullptr;
        return result;
    }
    static int read(sqlite3_file* storage, void* bytes, int count, sqlite3_int64 offset) noexcept {
        auto& file = wrapped(storage);
        return file.real->pMethods->xRead(file.real, bytes, count, offset);
    }
    static int write(sqlite3_file* storage, const void* bytes, int count, sqlite3_int64 offset) noexcept {
        auto& file = wrapped(storage);
        const auto result = file.real->pMethods->xWrite(file.real, bytes, count, offset);
        if (result != SQLITE_OK) file.owner->fail("underlying VFS write failed; partial-write extent is uncertain");
        file.owner->refresh(file);
        return result;
    }
    static int truncate(sqlite3_file* storage, sqlite3_int64 bytes) noexcept {
        auto& file = wrapped(storage);
        const auto result = file.real->pMethods->xTruncate(file.real, bytes);
        if (result != SQLITE_OK) file.owner->fail("underlying VFS truncate failed");
        file.owner->refresh(file);
        return result;
    }
    static int sync(sqlite3_file* storage, int flags) noexcept {
        auto& file = wrapped(storage);
        const auto result = file.real->pMethods->xSync(file.real, flags);
        if (result != SQLITE_OK) file.owner->fail("underlying VFS sync failed");
        file.owner->refresh(file);
        return result;
    }
    static int file_size(sqlite3_file* storage, sqlite3_int64* bytes) noexcept {
        auto& file = wrapped(storage);
        const auto result = file.real->pMethods->xFileSize(file.real, bytes);
        file.owner->observed_size(file, result, result == SQLITE_OK ? *bytes : -1);
        return result;
    }
    static int lock(sqlite3_file* storage, int level) noexcept {
        auto& file = wrapped(storage);
        return file.real->pMethods->xLock(file.real, level);
    }
    static int unlock(sqlite3_file* storage, int level) noexcept {
        auto& file = wrapped(storage);
        return file.real->pMethods->xUnlock(file.real, level);
    }
    static int reserved(sqlite3_file* storage, int* result) noexcept {
        auto& file = wrapped(storage);
        return file.real->pMethods->xCheckReservedLock(file.real, result);
    }
    static int control(sqlite3_file* storage, int operation, void* argument) noexcept {
        auto& file = wrapped(storage);
        const auto result = file.real->pMethods->xFileControl(file.real, operation, argument);
        if (result != SQLITE_OK && result != SQLITE_NOTFOUND) file.owner->fail("underlying VFS file control failed");
        // SIZE_HINT can extend a file, and CHUNK_SIZE changes truncation rounding.
        // Reading the real extent also covers successful platform-specific controls.
        file.owner->refresh(file);
        return result;
    }
    static int sector_size(sqlite3_file* storage) noexcept {
        auto& file = wrapped(storage);
        return file.real->pMethods->xSectorSize(file.real);
    }
    static int characteristics(sqlite3_file* storage) noexcept {
        auto& file = wrapped(storage);
        return file.real->pMethods->xDeviceCharacteristics(file.real);
    }
    static int shm_map(sqlite3_file* storage, int page, int size, int extend, void volatile** output) noexcept {
        auto& file = wrapped(storage);
        return file.real->pMethods->xShmMap(file.real, page, size, extend, output);
    }
    static int shm_lock(sqlite3_file* storage, int offset, int count, int flags) noexcept {
        auto& file = wrapped(storage);
        return file.real->pMethods->xShmLock(file.real, offset, count, flags);
    }
    static void shm_barrier(sqlite3_file* storage) noexcept {
        auto& file = wrapped(storage);
        file.real->pMethods->xShmBarrier(file.real);
    }
    static int shm_unmap(sqlite3_file* storage, int remove_flag) noexcept {
        auto& file = wrapped(storage);
        return file.real->pMethods->xShmUnmap(file.real, remove_flag);
    }
    static int fetch(sqlite3_file* storage, sqlite3_int64 offset, int count, void** output) noexcept {
        auto& file = wrapped(storage);
        const auto result = file.real->pMethods->xFetch(file.real, offset, count, output);
        if (result == SQLITE_OK && *output) file.owner->fail("mapped database I/O is outside VFS extent-observer coverage");
        return result;
    }
    static int unfetch(sqlite3_file* storage, sqlite3_int64 offset, void* value) noexcept {
        auto& file = wrapped(storage);
        return file.real->pMethods->xUnfetch(file.real, offset, value);
    }
    static int remove(sqlite3_vfs* vfs, const char* path, int sync_directory) noexcept {
        auto& owner = observer(vfs);
        const auto result = owner.base_->xDelete(owner.base_, path, sync_directory);
        if (result == SQLITE_IOERR_DELETE_NOENT) {
            for (const auto& record : owner.records_) if (path_equal(record, path))
                owner.fail("a tracked VFS file disappeared without an observed delete");
        } else if (result != SQLITE_OK) owner.fail("underlying VFS delete failed; file lifetime is uncertain");
        else for (auto& record : owner.records_) if (path_equal(record, path)) {
            record.linked = false;
            if (!record.references) owner.retire(record);
        }
        return result;
    }
    static int access(sqlite3_vfs* vfs, const char* path, int flags, int* output) noexcept {
        auto& owner = observer(vfs);
        return owner.base_->xAccess(owner.base_, path, flags, output);
    }
    static int full_path(sqlite3_vfs* vfs, const char* path, int size, char* output) noexcept {
        auto& owner = observer(vfs);
        return owner.base_->xFullPathname(owner.base_, path, size, output);
    }
    static void* dl_open(sqlite3_vfs* vfs, const char* path) noexcept {
        auto& owner = observer(vfs);
        return owner.base_->xDlOpen(owner.base_, path);
    }
    static void dl_error(sqlite3_vfs* vfs, int size, char* output) noexcept {
        auto& owner = observer(vfs);
        owner.base_->xDlError(owner.base_, size, output);
    }
    static auto dl_symbol(sqlite3_vfs* vfs, void* handle, const char* symbol) noexcept -> void (*)(void) {
        auto& owner = observer(vfs);
        return owner.base_->xDlSym(owner.base_, handle, symbol);
    }
    static void dl_close(sqlite3_vfs* vfs, void* handle) noexcept {
        auto& owner = observer(vfs);
        owner.base_->xDlClose(owner.base_, handle);
    }
    static int randomness(sqlite3_vfs* vfs, int bytes, char* output) noexcept {
        auto& owner = observer(vfs);
        return owner.base_->xRandomness(owner.base_, bytes, output);
    }
    static int sleep(sqlite3_vfs* vfs, int microseconds) noexcept {
        auto& owner = observer(vfs);
        return owner.base_->xSleep(owner.base_, microseconds);
    }
    static int current_time(sqlite3_vfs* vfs, double* output) noexcept {
        auto& owner = observer(vfs);
        return owner.base_->xCurrentTime(owner.base_, output);
    }
    static int last_error(sqlite3_vfs* vfs, int size, char* output) noexcept {
        auto& owner = observer(vfs);
        return owner.base_->xGetLastError(owner.base_, size, output);
    }
    static int current_time_int64(sqlite3_vfs* vfs, sqlite3_int64* output) noexcept {
        auto& owner = observer(vfs);
        return owner.base_->xCurrentTimeInt64(owner.base_, output);
    }
    static int set_system_call(sqlite3_vfs* vfs, const char* name, sqlite3_syscall_ptr function) noexcept {
        auto& owner = observer(vfs);
        return owner.base_->xSetSystemCall(owner.base_, name, function);
    }
    static sqlite3_syscall_ptr get_system_call(sqlite3_vfs* vfs, const char* name) noexcept {
        auto& owner = observer(vfs);
        return owner.base_->xGetSystemCall(owner.base_, name);
    }
    static const char* next_system_call(sqlite3_vfs* vfs, const char* name) noexcept {
        auto& owner = observer(vfs);
        return owner.base_->xNextSystemCall(owner.base_, name);
    }
};

} // namespace private_index_vfs
