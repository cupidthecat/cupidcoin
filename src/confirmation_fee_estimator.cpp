// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "cupid/confirmation_fee_estimator.hpp"
#include "cupid/chain.hpp"
#include "cupid/crypto.hpp"
#include "cupid/storage.hpp"
#include <algorithm>
#include <cerrno>
#include <fcntl.h>
#include <limits>
#include <sys/stat.h>
#include <unistd.h>

namespace cupid {
namespace {
constexpr std::array<Byte, 8> magic{'C','U','P','F','E','E',1,0};
constexpr std::string_view file_tag = "CupidCoin/confirmation-fees/v1";
constexpr std::string_view pool_tag = "CupidCoin/confirmation-fee-pool/v1";
constexpr std::size_t record_bytes = 48 + 4 * 8 + 1;
constexpr std::size_t max_file = 8 + 4 + 4 * 48 + 2 * 8 + 4 +
    MAX_CONFIRMATION_FEE_RECORDS * record_bytes + 48;
constexpr std::uint64_t min_bytes = 5428; // 41 + 5325 + 58 + 4
static_assert(MAX_MONEY <= std::numeric_limits<Amount>::max() / 1000);

template<class T> void put(Bytes& bytes, T value) {
    for (std::size_t i = 0; i < sizeof(T); ++i)
        bytes.push_back(static_cast<Byte>(value >> (8 * i)));
}
void put_hash(Bytes& bytes, const Hash& hash) { bytes.insert(bytes.end(), hash.begin(), hash.end()); }
class Reader {
public:
    explicit Reader(std::span<const Byte> bytes) : bytes_(bytes) {}
    std::span<const Byte> take(std::size_t count) {
        if (count > bytes_.size()) throw Error("truncated confirmation fee history");
        auto result = bytes_.first(count);
        bytes_ = bytes_.subspan(count);
        return result;
    }
    template<class T> T get() {
        const auto field = take(sizeof(T));
        std::uint64_t result = 0;
        for (std::size_t i = 0; i < sizeof(T); ++i)
            result |= std::uint64_t{field[i]} << (8 * i);
        return static_cast<T>(result);
    }
    Hash hash() {
        Hash result{};
        const auto field = take(result.size());
        std::copy(field.begin(), field.end(), result.begin());
        return result;
    }
    bool empty() const { return bytes_.empty(); }
private:
    std::span<const Byte> bytes_;
};

Hash pool_commitment(std::span<const FeePoolEntry> pending) {
    Bytes bytes;
    put(bytes, static_cast<std::uint32_t>(pending.size()));
    for (const auto& entry : pending) {
        put_hash(bytes, entry.id);
        put(bytes, entry.fee);
        put(bytes, static_cast<std::uint64_t>(entry.bytes));
        put(bytes, entry.admitted_at);
    }
    return tagged_hash(pool_tag, bytes);
}

const FeePoolEntry* find_pending(std::span<const FeePoolEntry> pending, const Hash& id) {
    const auto found = std::ranges::find(pending, id, &FeePoolEntry::id);
    return found == pending.end() ? nullptr : &*found;
}

bool within_window(std::uint64_t admitted, std::uint64_t height) {
    return admitted <= height && height - admitted < CONFIRMATION_FEE_WINDOW;
}

Amount bucket_for(Amount fee, std::uint64_t bytes) {
    const auto numerator = fee * 1000;
    const auto rate = numerator / bytes + (numerator % bytes != 0 ? 1 : 0);
    if (rate == 0) return 0;
    Amount bucket = 1;
    while (bucket < rate) bucket *= 2;
    return bucket;
}

bool passes(std::uint64_t successes, std::uint64_t total) {
    return successes * 100 >= total * CONFIRMATION_FEE_SUCCESS_PERCENT;
}

struct File {
    int fd;
    ~File() { if (fd >= 0) ::close(fd); }
    File(const File&) = delete;
    File& operator=(const File&) = delete;
    explicit File(int descriptor) : fd(descriptor) {}
};

void check_regular(int fd) {
    struct stat info{};
    if (::fstat(fd, &info) != 0 || !S_ISREG(info.st_mode) || info.st_nlink != 1)
        throw Error("confirmation fee history is not a private regular file");
}
void truncate_file(int fd) {
    if (::ftruncate(fd, 0) != 0 || ::fsync(fd) != 0)
        throw Error("cannot durably invalidate confirmation fee history");
}
void overwrite_file(int fd, std::span<const Byte> data) {
    truncate_file(fd);
    while (!data.empty()) {
        const auto written = ::write(fd, data.data(), data.size());
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) throw Error("cannot write confirmation fee history");
        data = data.subspan(static_cast<std::size_t>(written));
    }
    if (::fsync(fd) != 0) throw Error("cannot sync confirmation fee history");
}
} // namespace

ConfirmationFeeEstimator::ConfirmationFeeEstimator(std::filesystem::path file) : file_(std::move(file)) {}

void ConfirmationFeeEstimator::reset(std::uint64_t height) noexcept {
    records_.clear();
    start_height_ = height;
    available_ = true;
}

void ConfirmationFeeEstimator::unavailable(std::uint64_t height) noexcept {
    reset(height);
    available_ = false;
}

void ConfirmationFeeEstimator::load(const Chain& chain, std::span<const FeePoolEntry> pending,
                                    const Hash& policy) noexcept {
    const auto height = chain.tip_header().height;
    reset(height);
    policy_ = policy;
    try {
        if (!std::filesystem::exists(file_)) return;
        const auto data = read_file(file_, max_file);
        if (data.empty()) return; // Deliberately invalidated before pool publication.
        if (data.size() < Hash{}.size()) throw Error("truncated confirmation fee history checksum");
        const auto payload = std::span(data).first(data.size() - Hash{}.size());
        if (!std::ranges::equal(tagged_hash(file_tag, payload), std::span(data).last(Hash{}.size())))
            throw Error("confirmation fee history checksum mismatch");
        Reader reader(payload);
        if (!std::ranges::equal(reader.take(magic.size()), magic) ||
            reader.get<std::uint32_t>() != chain.params().network ||
            reader.hash() != chain.genesis_id() || reader.hash() != policy_ ||
            reader.hash() != chain.tip() || reader.hash() != pool_commitment(pending) ||
            reader.get<std::uint64_t>() != height)
            return; // A different profile, policy, tip or pool is not an observation.
        const auto start = reader.get<std::uint64_t>();
        const auto count = reader.get<std::uint32_t>();
        if (start > height || count > MAX_CONFIRMATION_FEE_RECORDS)
            throw Error("invalid confirmation fee history bounds");
        std::map<Hash, Record> restored;
        std::map<std::uint64_t, std::vector<Hash>> confirmations;
        Hash last{};
        for (std::uint32_t i = 0; i < count; ++i) {
            const auto id = reader.hash();
            const Record record{reader.get<std::uint64_t>(), reader.get<Amount>(),
                reader.get<std::uint64_t>(), static_cast<Outcome>(reader.get<Byte>()),
                reader.get<std::uint64_t>()};
            if (is_zero(id) || (i != 0 && !(last < id)) ||
                record.admitted < start || !within_window(record.admitted, height) ||
                record.fee > MAX_MONEY || record.bytes < min_bytes || record.bytes > MAX_TX_BYTES + 4 ||
                record.outcome > Outcome::removed)
                throw Error("invalid confirmation fee record");
            if (record.outcome == Outcome::confirmed) {
                if (record.confirmed <= record.admitted || record.confirmed > height)
                    throw Error("confirmation fee record is not on the selected chain");
                confirmations[record.confirmed].push_back(id);
            } else if (record.confirmed != 0) {
                throw Error("unconfirmed fee record has a confirmation height");
            }
            if (record.outcome == Outcome::pending) {
                const auto* entry = find_pending(pending, id);
                if (!entry || entry->fee != record.fee || entry->bytes != record.bytes)
                    throw Error("confirmation fee record differs from restored pool");
            }
            restored.emplace(id, record);
            last = id;
        }
        if (!reader.empty()) throw Error("trailing confirmation fee history");
        // The file is sorted by transaction identifier. Group confirmations
        // by height so each historical undo is acquired only once per load.
        for (const auto& [confirmed, ids] : confirmations) {
            const auto undo = chain.delta(chain.active_id(confirmed));
            for (const auto& id : ids)
                if (!undo->transaction_ids.contains(id))
                    throw Error("confirmation fee record is not on the selected chain");
        }
        records_ = std::move(restored);
        start_height_ = start;
    } catch (...) {
        unavailable(height);
    }
}

void ConfirmationFeeEstimator::before_pool_change() {
    // The file is never renamed after creation. After a successful truncate
    // and fsync, an interrupted same-tip pool replacement cannot resurrect an
    // older snapshot even if the same transactions are admitted again.
    const File file(::open(file_.c_str(), O_WRONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
    if (file.fd < 0) {
        if (errno == ENOENT) return;
        available_ = false;
        throw Error("cannot invalidate confirmation fee history before pool publication");
    }
    try {
        check_regular(file.fd);
        truncate_file(file.fd);
    } catch (...) {
        available_ = false;
        throw;
    }
}

void ConfirmationFeeEstimator::persist(const Chain& chain, std::span<const FeePoolEntry> pending) {
    if (records_.empty()) return;
    Bytes data(magic.begin(), magic.end());
    put(data, chain.params().network);
    put_hash(data, chain.genesis_id());
    put_hash(data, policy_);
    put_hash(data, chain.tip());
    put_hash(data, pool_commitment(pending));
    put(data, chain.tip_header().height);
    put(data, start_height_);
    put(data, static_cast<std::uint32_t>(records_.size()));
    for (const auto& [id, record] : records_) {
        put_hash(data, id);
        put(data, record.admitted);
        put(data, record.fee);
        put(data, record.bytes);
        put(data, static_cast<Byte>(record.outcome));
        put(data, record.confirmed);
    }
    put_hash(data, tagged_hash(file_tag, data));
    const File file(::open(file_.c_str(), O_WRONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
    if (file.fd < 0) {
        if (errno != ENOENT) throw Error("cannot open confirmation fee history for writing");
        write_file_new(file_, data);
        return;
    }
    check_regular(file.fd);
    overwrite_file(file.fd, data);
}

void ConfirmationFeeEstimator::published(const Chain& chain, std::span<const FeePoolEntry> pending,
        std::optional<Hash> newly_admitted, bool extension, bool reorganization) noexcept {
    const auto height = chain.tip_header().height;
    try {
        if (!available_ || reorganization) reset(height);
        std::erase_if(records_, [height](const auto& item) {
            return !within_window(item.second.admitted, height);
        });
        std::shared_ptr<const LedgerDelta> confirmed;
        for (auto& [id, record] : records_) {
            if (record.outcome != Outcome::pending) continue;
            if (extension && !confirmed) confirmed = chain.delta(chain.tip());
            if (confirmed && confirmed->transaction_ids.contains(id)) {
                record.outcome = Outcome::confirmed;
                record.confirmed = height;
            } else if (!find_pending(pending, id) || (newly_admitted && *newly_admitted == id)) {
                // A removal (even if the same ID was immediately readmitted)
                // ends this observation. Never infer a subsequent success.
                record.outcome = Outcome::removed;
            }
        }
        if (newly_admitted && !records_.contains(*newly_admitted)) {
            if (records_.size() == MAX_CONFIRMATION_FEE_RECORDS) reset(height);
            const auto* entry = find_pending(pending, *newly_admitted);
            if (!entry) throw Error("admission is absent from published pool");
            records_.emplace(entry->id, Record{height, entry->fee, entry->bytes, Outcome::pending, 0});
        }
        persist(chain, pending);
    } catch (...) {
        unavailable(height);
    }
}

ConfirmationFeeEstimate ConfirmationFeeEstimator::estimate(const Chain& chain,
        std::span<const FeePoolEntry> pending, std::uint64_t target, std::optional<Hash> expected_tip) const {
    if (target == 0 || target > MAX_CONFIRMATION_FEE_TARGET)
        throw Error("confirmation fee target requires 1..24 blocks");
    ConfirmationFeeEstimate result;
    result.tip = chain.tip();
    result.tip_height = chain.tip_header().height;
    result.target = target;
    result.history_start_height = start_height_;
    if (expected_tip && *expected_tip != result.tip) throw Error("confirmation fee estimate tip changed");
    for (const auto& entry : pending) {
        const auto found = records_.find(entry.id);
        if (found == records_.end() || found->second.outcome != Outcome::pending ||
            found->second.fee != entry.fee || found->second.bytes != entry.bytes)
            ++result.unknown_pending;
    }
    if (!available_) {
        result.status = ConfirmationFeeStatus::unavailable;
        return result;
    }
    struct Bucket {
        std::uint64_t count{}, successes{};
        std::set<std::uint64_t> admissions, confirmations;
    };
    std::map<Amount, Bucket, std::greater<Amount>> buckets;
    for (const auto& [id, record] : records_) {
        (void)id;
        if (result.tip_height - record.admitted < target) {
            ++result.immature;
            continue;
        }
        ++result.observations;
        auto& bucket = buckets[bucket_for(record.fee, record.bytes)];
        ++bucket.count;
        bucket.admissions.insert(record.admitted);
        if (record.outcome == Outcome::confirmed && record.confirmed - record.admitted <= target) {
            ++bucket.successes;
            bucket.confirmations.insert(record.confirmed);
            ++result.successes;
        } else if (record.outcome == Outcome::removed) {
            ++result.removed;
        }
    }
    if (result.unknown_pending != 0) {
        result.status = ConfirmationFeeStatus::unknown_pending;
        return result;
    }
    std::uint64_t total = 0, successes = 0;
    for (const auto& [rate, bucket] : buckets) {
        total += bucket.count;
        successes += bucket.successes;
        // Require independent evidence in the candidate bucket as well as a
        // passing cumulative tail; never extrapolate through a sparse bucket.
        if (bucket.count < MIN_CONFIRMATION_FEE_SAMPLES ||
            bucket.admissions.size() < MIN_CONFIRMATION_FEE_BLOCKS)
            continue;
        if (!passes(bucket.successes, bucket.count) || !passes(successes, total)) break;
        if (bucket.confirmations.size() < MIN_CONFIRMATION_FEE_BLOCKS) continue;
        // The rounded bucket ceiling must itself permit a finite fee quote.
        if (rate > (MAX_MONEY * 1000) / min_bytes) continue;
        result.status = ConfirmationFeeStatus::estimated;
        result.rate_per_kb = rate;
        result.sample_count = bucket.count;
        result.sample_successes = bucket.successes;
        result.sample_admission_blocks = bucket.admissions.size();
        result.sample_confirmation_blocks = bucket.confirmations.size();
        result.tail_count = total;
        result.tail_successes = successes;
    }
    return result;
}
} // namespace cupid
