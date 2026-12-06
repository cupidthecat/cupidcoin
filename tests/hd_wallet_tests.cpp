// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "cupid/hd_wallet.hpp"
#include "hd_wallet_envelope.hpp"
#include "wallet_file.hpp"
#include "wallet_file_hooks.hpp"
#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <fstream>
#include <iostream>
#ifdef _WIN32
#include "windows_wallet_fixture.hpp"
#include <openssl/rand.h>
#else
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace {
using namespace cupid;
using Wallet = RegtestHdWallet;
using wallet_file::testing::Event;
using wallet_file::testing::Hooks;
constexpr WalletPurpose receive = WalletPurpose::receive;
constexpr WalletPurpose change = WalletPurpose::change;
constexpr std::string_view password = "deterministic test passphrase";
constexpr std::string_view new_password = "backup test passphrase";

std::span<const Byte> bytes(std::string_view text) {
    return {reinterpret_cast<const Byte*>(text.data()), text.size()};
}

void check(bool condition, const char* message) {
    if (!condition) throw Error(message);
}

template<class Action> void rejects(Action action, const char* message) {
    try { action(); }
    catch (const Error&) { return; }
    throw Error(message);
}

struct TemporaryDirectory {
    std::filesystem::path path;
    TemporaryDirectory() {
#ifdef _WIN32
        std::array<Byte, 16> random{};
        check(RAND_bytes(random.data(), static_cast<int>(random.size())) == 1, "Cannot name test directory");
        path = std::filesystem::temp_directory_path() / ("cupid-hd-vault-" + hex(random));
        test_data::create_windows_wallet_fixture_directory(path);
#else
        auto pattern = (std::filesystem::temp_directory_path() / "cupid-hd-vault-XXXXXX").string();
        check(::mkdtemp(pattern.data()) != nullptr, "Cannot create test directory");
        path = pattern;
#endif
    }
    ~TemporaryDirectory() {
        std::error_code error;
        std::filesystem::remove_all(path, error);
    }
};

Bytes read_file(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    check(file.is_open(), "Cannot open test file");
    return Bytes(std::istreambuf_iterator<char>(file), {});
}

bool fail_file_sync(bool directory) { return !directory; }

bool fail_directory_sync(bool directory) { return directory; }

struct ActiveHooks {
    explicit ActiveHooks(const Hooks& hooks) { wallet_file::testing::set_hooks(&hooks); }
    ~ActiveHooks() { wallet_file::testing::set_hooks(nullptr); }
};

Event crash_at = Event::file_synced;
void crash_on_event(Event event) {
    if (event != crash_at) return;
#ifdef _WIN32
    ExitProcess(88);
#else
    ::_exit(88);
#endif
}

#ifdef _WIN32
std::filesystem::path test_executable;
#endif

void crash_issue(const std::filesystem::path& file, Event event) {
#ifdef _WIN32
    const auto command = std::to_wstring(static_cast<int>(event)) + L" \"" + file.native() + L"\"";
    check(test_data::run_windows_wallet_fixture_child(test_executable, command) == 88,
          "Wallet test did not reach crash boundary");
#else
    const auto child = ::fork();
    check(child >= 0, "Cannot fork wallet test");
    if (child == 0) {
        crash_at = event;
        const Hooks hooks{.event = crash_on_event};
        ActiveHooks active(hooks);
        try { (void)Wallet::issue(file, bytes(password), receive); }
        catch (...) { ::_exit(89); }
        ::_exit(90);
    }
    int status = 0;
    check(::waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 88,
          "Wallet test did not reach crash boundary");
#endif
}

void test_recovery(const std::filesystem::path& directory) {
    const auto file = directory / "primary.chd";
    const auto backup = directory / "backup.chd";
    const auto restored = directory / "restored.chd";
    const auto separate = directory / "separate.chd";
    const auto pass = bytes(password);
    const auto new_pass = bytes(new_password);
    Wallet::create(file, pass);
    check(Wallet::load(file, pass) == HdWalletState{}, "New vault has issued addresses");
    const auto initial = read_file(file);
    check(initial.size() == hd_wallet_envelope::file_bytes, "Unexpected CHD file length");
    check(std::equal(initial.begin(), initial.begin() + 8, "CUPHDW\1\0"), "Unexpected CHD format identifier");
#ifdef _WIN32
    Bytes private_file(initial.size() + 1);
    check(wallet_file::read_private(file, private_file, initial.size()) == initial.size(),
          "Vault file is not private");
    rejects([&] { Wallet::create(directory / ".WALLET.LOCK", pass); }, "Accepted a lock filename alias");
#else
    struct stat info{};
    check(::stat(file.c_str(), &info) == 0 && (info.st_mode & 0777) == 0600,
          "Vault file is not private");
#endif
    rejects([&] { Wallet::create(file, pass); }, "Overwrote existing wallet");
    rejects([&] { (void)Wallet::load(file, new_pass); }, "Accepted wrong password");
    rejects([&] { (void)Wallet::key(file, pass, receive, 0); }, "Returned unissued key");
    rejects([&] { (void)Wallet::export_owners(file, pass, receive, 0, 1); }, "Exported unissued owner");
    check(read_file(file) == initial, "Rejected operations changed vault");

    const auto first = Wallet::issue(file, pass, receive);
    const auto first_change = Wallet::issue(file, pass, change);
    check(first.index == 0 && first.purpose == receive && first_change.index == 0 &&
          first_change.purpose == change && first.owner != first_change.owner, "Purpose paths collided");
    check(Wallet::load(file, pass) == HdWalletState{1, 1}, "Counters were not persisted");
    const auto prior = read_file(file);
    Wallet::backup(file, pass, backup, new_pass);
    check(read_file(file) == prior && read_file(backup) != prior, "Backup changed or copied source ciphertext");
    rejects([&] { (void)Wallet::load(backup, pass); }, "Backup accepted old password");
    rejects([&] { Wallet::restore(backup, new_pass, file, pass); }, "Restore replaced existing wallet");
    Wallet::restore(backup, new_pass, restored, pass);
    check(Wallet::load(restored, pass) == HdWalletState{1, 1}, "Restore lost issuance counters");
    const auto second = Wallet::issue(file, pass, receive);
    check(second.index == 1 && second.owner != first.owner, "Receive index was reused");
    check(Wallet::export_owners(file, pass, receive, 0, 2) == std::vector<HdWalletAddress>{first, second},
          "Export returned incorrect owner commitments");
    check(Wallet::recovery_owners(restored, pass, receive, 1, 1) == std::vector<HdWalletAddress>{second},
          "Stale backup could not derive a later address");
    rejects([&] { (void)Wallet::export_owners(restored, pass, receive, 1, 1); },
            "Export treated a preview as issued");
    Wallet::advance_recovery(restored, pass, {2, 1});
    rejects([&] { Wallet::advance_recovery(restored, pass, {1, 1}); }, "Accepted decreasing counter");
    const auto original_key = Wallet::key(file, pass, receive, 1);
    const auto recovered_key = Wallet::key(restored, pass, receive, 1);
    const Bytes message{1, 2, 3, 4};
    check(original_key.public_key() == recovered_key.public_key() && recovered_key.owner() == second.owner &&
          verify_signature(original_key.public_key(), recovered_key.sign(message), message),
          "Restored key cannot sign for its original owner");
    check(Wallet::issue(file, pass, receive) == Wallet::issue(restored, pass, receive),
          "Advanced backup did not resume at the next index");

    Wallet::create(separate, pass);
    check(Wallet::issue(separate, pass, receive).owner != first.owner, "New wallets reused random roots");
    rejects([&] { (void)Wallet::issue(file, pass, static_cast<WalletPurpose>(255)); }, "Accepted invalid purpose");
    rejects([&] { (void)Wallet::recovery_owners(file, pass, receive, MAX_HD_WALLET_COUNT, 1); },
            "Accepted out-of-range index");
    rejects([&] { (void)Wallet::recovery_owners(file, pass, receive, 0, MAX_HD_EXPORT_PAGE + 1); },
            "Accepted oversized page");
    {
        wallet_file::Lock lock(directory);
        rejects([&] { (void)Wallet::issue(file, pass, receive); }, "Issued without directory lock");
    }
}

void test_import_and_corruption(const std::filesystem::path& directory) {
    const auto file = directory / "import.chd";
    const auto pass = bytes(password);
    std::array<Byte, REGTEST_WALLET_ROOT_BYTES> root{};
    for (std::size_t i = 0; i < root.size(); ++i) root[i] = static_cast<Byte>(i);
    rejects([&] { Wallet::recover(file, pass, std::span<const Byte>(root).first(47), {}); },
            "Accepted a short root");
    rejects([&] { Wallet::recover(file, pass, root, {MAX_HD_WALLET_COUNT + 1, 0}); },
            "Accepted oversized recovery count");
    Wallet::recover(file, pass, root, {17, MAX_HD_WALLET_COUNT});
    const RegtestWalletRoot reference(root);
    const auto expected = KeyPair::derive_from_seed(reference.derive(0, receive, 17));
    check(Wallet::issue(file, pass, receive).owner == expected.owner(), "Incorrect derivation path");
    rejects([&] { (void)Wallet::issue(file, pass, change); }, "Issued beyond the counter limit");
    rejects([&] { (void)KeyPair::load_encrypted(file, pass); }, "CPW loader accepted CHD");

    const auto original = read_file(file);
    for (const auto offset : {std::size_t{0}, std::size_t{8}, std::size_t{24},
                              std::size_t{36}, std::size_t{40}, original.size() - 1}) {
        const auto damaged = directory / ("damaged-" + std::to_string(offset));
        auto data = original;
        data[offset] ^= 1;
        wallet_file::write_private(damaged, data);
        rejects([&] { (void)Wallet::load(damaged, pass); }, "Accepted damaged envelope");
        rejects([&] { (void)Wallet::issue(damaged, pass, receive); }, "Issued from damaged envelope");
        check(read_file(damaged) == data, "Damaged wallet was replaced");
    }
    const auto truncated = directory / "truncated.chd";
    wallet_file::write_private(truncated, std::span<const Byte>(original).first(original.size() - 1));
    rejects([&] { (void)Wallet::load(truncated, pass); }, "Accepted truncated envelope");
    const auto appended = directory / "appended.chd";
    auto extra = original;
    extra.push_back(0);
    wallet_file::write_private(appended, extra);
    rejects([&] { (void)Wallet::load(appended, pass); }, "Accepted appended bytes");

    const auto invalid_count = directory / "invalid-count.chd";
    std::array<Byte, hd_wallet_envelope::payload_bytes> invalid{};
    invalid[REGTEST_WALLET_ROOT_BYTES + 3] = 0xff;
    wallet_file::write_private(invalid_count, hd_wallet_envelope::seal(invalid, pass));
    rejects([&] { (void)Wallet::load(invalid_count, pass); }, "Accepted authenticated invalid counter");

    const auto legacy = directory / "legacy.cpw";
    KeyPair::generate().save_encrypted(legacy, pass);
    rejects([&] { (void)Wallet::load(legacy, pass); }, "HD loader accepted CPW");
}

void test_publication(const std::filesystem::path& directory) {
    const auto pass = bytes(password);
    const auto file = directory / "faults.chd";
    const auto failed_create = directory / "failed-create.chd";
    Wallet::create(file, pass);
    const auto initial = read_file(file);
    {
        const Hooks hooks{.fail_sync = fail_file_sync};
        ActiveHooks active(hooks);
        rejects([&] { Wallet::create(failed_create, pass); }, "Reported success before create sync");
        rejects([&] { (void)Wallet::issue(file, pass, receive); }, "Reported success before replacement sync");
    }
    check(!std::filesystem::exists(failed_create) && read_file(file) == initial,
          "Prepublication failure changed destination");
    crash_issue(file, Event::file_synced);
    check(read_file(file) == initial, "Crash before rename changed wallet");
    crash_issue(file, Event::published);
    check(Wallet::load(file, pass) == HdWalletState{1, 0}, "Crash after rename lost committed counter");
    {
        const Hooks hooks{.fail_sync = fail_directory_sync};
        ActiveHooks active(hooks);
        rejects([&] { (void)Wallet::issue(file, pass, receive); }, "Reported success after failed directory sync");
    }
    check(Wallet::load(file, pass) == HdWalletState{2, 0}, "Uncertain publication was removed");
    check(Wallet::issue(file, pass, receive).index == 2, "Retry reused an uncertain address");

    const auto prior = Wallet::snapshot(file, pass);
    {
        const Hooks hooks{.fail_sync = fail_file_sync};
        ActiveHooks active(hooks);
        rejects([&] { Wallet::rotate_passphrase(file, pass, bytes(new_password)); },
                "Rotation reported success before replacement sync");
    }
    check(Wallet::snapshot(file, pass) == prior, "Failed rotation changed the original encrypted vault");
    {
        const Hooks hooks{.fail_sync = fail_directory_sync};
        ActiveHooks active(hooks);
        rejects([&] { Wallet::rotate_passphrase(file, pass, bytes(new_password)); },
                "Rotation reported success after failed directory sync");
    }
    const auto published = Wallet::snapshot(file, bytes(new_password));
    check(published.state == prior.state && published.anchor == prior.anchor && published.envelope != prior.envelope,
          "Uncertain rotation did not leave the same vault with the replacement passphrase");
    rejects([&] { Wallet::snapshot(file, pass); }, "Uncertain rotation retained the old passphrase");
}

void test_spend_session(const std::filesystem::path& directory) {
    const auto file = directory / "spend.chd";
    const auto pass = bytes(password);
    Wallet::create(file, pass);
    const auto first = Wallet::issue(file, pass, receive);
    const auto second = Wallet::issue(file, pass, receive);
    const auto old_change = Wallet::issue(file, pass, change);
    const auto fresh_change = Wallet::recovery_owners(file, pass, change, 1, 1).front();
    const auto before = read_file(file);
    rejects([&] { (void)Wallet::begin_spend(file, bytes(new_password)); },
            "Opened spend session with wrong password");
    check(read_file(file) == before, "Wrong password consumed change reservation");
    {
        wallet_file::Lock lock(directory);
        rejects([&] { (void)Wallet::begin_spend(file, pass); }, "Opened spend session without directory lock");
    }
    {
        const auto session = Wallet::begin_spend(file, pass);
        const std::vector<HdWalletAddress> expected{first, second, old_change, fresh_change};
        check(session.keys.size() == expected.size() && session.change == fresh_change,
              "Spend session omitted keys or returned wrong change owner");
        check(Wallet::load(file, pass) == HdWalletState{2, 2}, "Spend session returned before change reservation");
        const Bytes message{4, 3, 2, 1};
        for (std::size_t i = 0; i < expected.size(); ++i) {
            const auto& entry = session.keys[i];
            const auto standalone = Wallet::key(file, pass, expected[i].purpose, expected[i].index);
            check(entry.address == expected[i] && entry.key.owner() == expected[i].owner &&
                  entry.key.public_key() == standalone.public_key() &&
                  verify_signature(standalone.public_key(), entry.key.sign(message), message),
                  "Spend session key did not match its issued owner");
        }
    }
    // Abandon the first session without constructing a transaction. The next
    // session must still reserve a different change address.
    const auto next = Wallet::begin_spend(file, pass);
    check(next.keys.size() == 5 && next.keys[3].address == fresh_change &&
          next.change.purpose == change && next.change.index == 2 &&
          next.change.owner != fresh_change.owner && next.keys.back().address == next.change &&
          Wallet::load(file, pass) == HdWalletState{2, 3},
          "Abandoned spend session reused change");

    const auto empty = directory / "empty-spend.chd";
    Wallet::create(empty, pass);
    const auto initial = Wallet::begin_spend(empty, pass);
    check(initial.keys.size() == 1 && initial.change == initial.keys.front().address &&
          initial.change.purpose == change && initial.change.index == 0 &&
          initial.keys.front().key.owner() == initial.change.owner &&
          Wallet::load(empty, pass) == HdWalletState{0, 1}, "Empty vault reserved incorrect change");
}

void test_spend_bounds(const std::filesystem::path& directory) {
    const auto file = directory / "bounded-spend.chd";
    const auto pass = bytes(password);
    constexpr std::array<Byte, REGTEST_WALLET_ROOT_BYTES> root{};
    constexpr std::uint32_t receive_count = 128;
    constexpr std::uint32_t change_count = MAX_HD_SPEND_OWNERS - receive_count - 1;
    Wallet::recover(file, pass, root, {receive_count, change_count});
    const auto session = Wallet::begin_spend(file, pass);
    check(session.keys.size() == MAX_HD_SPEND_OWNERS &&
          session.change.purpose == change && session.change.index == change_count &&
          session.change == session.keys.back().address &&
          Wallet::load(file, pass) == HdWalletState{receive_count, change_count + 1},
          "Spend session rejected or truncated the supported limit");
    const RegtestWalletRoot reference(root);
    std::set<Hash> owners;
    for (std::uint32_t i = 0; i < MAX_HD_SPEND_OWNERS; ++i) {
        const auto purpose = i < receive_count ? receive : change;
        const auto index = purpose == receive ? i : i - receive_count;
        const auto expected = KeyPair::derive_from_seed(reference.derive(0, purpose, index));
        const auto& entry = session.keys[i];
        check(entry.address == HdWalletAddress{purpose, index, expected.owner()} &&
              entry.key.public_key() == expected.public_key() &&
              owners.insert(entry.address.owner).second, "Bounded session omitted or duplicated an owner");
    }
    const auto full = read_file(file);
    rejects([&] { (void)Wallet::begin_spend(file, pass); }, "Spend session accepted 257 owners");
    check(read_file(file) == full, "Over-limit spend session consumed change");
    Wallet::advance_recovery(file, pass, {MAX_HD_WALLET_COUNT, MAX_HD_WALLET_COUNT});
    const auto oversized = read_file(file);
    rejects([&] { (void)Wallet::begin_spend(file, pass); }, "Spend session accepted oversized counters");
    check(read_file(file) == oversized, "Oversized spend session changed vault");
}

void test_spend_publication(const std::filesystem::path& directory) {
    const auto file = directory / "spend-faults.chd";
    const auto pass = bytes(password);
    Wallet::create(file, pass);
    const auto original = read_file(file);
    {
        const Hooks hooks{.fail_sync = fail_file_sync};
        ActiveHooks active(hooks);
        rejects([&] { (void)Wallet::begin_spend(file, pass); }, "Spend session returned before replacement sync");
    }
    check(read_file(file) == original && Wallet::load(file, pass) == HdWalletState{},
          "Prepublication failure consumed change");
    {
        const Hooks hooks{.fail_sync = fail_directory_sync};
        ActiveHooks active(hooks);
        rejects([&] { (void)Wallet::begin_spend(file, pass); }, "Spend session returned after failed directory sync");
    }
    check(Wallet::load(file, pass) == HdWalletState{0, 1}, "Uncertain spend reservation was rolled back");
    const auto next = Wallet::begin_spend(file, pass);
    check(next.keys.size() == 2 && next.change.index == 1 && next.keys.front().address.index == 0,
          "Spend session retried an uncertain change reservation");
}

void test_private_profile(const std::filesystem::path& directory) {
    constexpr auto network = PRIVATE_TEST_NETWORK;
    const auto primary = directory / "private.chdi";
    const auto imported = directory / "private-import.chdi";
    const auto backup = directory / "private-backup.chdi";
    const auto restored = directory / "private-restored.chdi";
    const auto pass = bytes(password);
    const auto alternate = bytes(new_password);
    std::array<Byte, REGTEST_WALLET_ROOT_BYTES> fixture{};
    for (std::size_t i = 0; i < fixture.size(); ++i) fixture[i] = static_cast<Byte>(i);

    TestHdWallet::create(primary, pass, network);
    const auto initial = read_file(primary);
    check(initial.size() == 113 && std::equal(initial.begin(), initial.begin() + 8, "CUPHDI\1\0"),
          "Private-test envelope did not use its distinct authenticated format");
    check(TestHdWallet::load(primary, pass, network) == HdWalletState{}, "New private wallet was suspended");
    rejects([&] { (void)Wallet::load(primary, pass); }, "Regtest loader accepted private-test vault");
    rejects([&] { (void)TestHdWallet::load(primary, alternate, network); }, "Accepted wrong private passphrase");
    rejects([&] { (void)TestHdWallet::load(primary, pass, 0); }, "Accepted unassigned wallet profile");
    check(read_file(primary) == initial, "Rejected profile or passphrase changed wallet");

    TestHdWallet::recover(imported, pass, fixture, {1, 1}, network);
    check(TestHdWallet::load(imported, pass, network) == HdWalletState{1, 1, true},
          "Private root import did not suspend issuance");
    const TestWalletRoot regtest_root(fixture);
    const TestWalletRoot private_root(fixture, network);
    const auto expected = KeyPair::derive_from_seed(private_root.derive(0, receive, 0));
    const auto regtest_key = KeyPair::derive_from_seed(regtest_root.derive(0, receive, 0));
    check(expected.owner() != regtest_key.owner() &&
          TestHdWallet::key(imported, pass, receive, 0, network).owner() == expected.owner(),
          "Private-test derivation not separated from regtest");
    rejects([&] { (void)TestHdWallet::issue(imported, pass, receive, network); }, "Issued from suspended root import");
    TestHdWallet::advance_recovery(imported, pass, {2, 1}, network);
    check(TestHdWallet::load(imported, pass, network) == HdWalletState{2, 1, true},
          "Counter advance inadvertently resumed issuance");
    rejects([&] { TestHdWallet::resume_issuance(imported, pass, {1, 1}, network); },
            "Resumption allowed decreasing bounds");
    const auto suspended = read_file(imported);
    {
        const Hooks hooks{.fail_sync = fail_file_sync};
        ActiveHooks active(hooks);
        rejects([&] { TestHdWallet::resume_issuance(imported, pass, {2, 1}, network); },
                "Reported resumption before file sync");
    }
    check(read_file(imported) == suspended && TestHdWallet::load(imported, pass, network).issuance_suspended,
          "Failed resumption changed authenticated suspension");
    {
        const Hooks hooks{.fail_sync = fail_directory_sync};
        ActiveHooks active(hooks);
        rejects([&] { TestHdWallet::resume_issuance(imported, pass, {2, 1}, network); },
                "Reported resumption after uncertain directory sync");
    }
    check(TestHdWallet::load(imported, pass, network) == HdWalletState{2, 1, false},
          "Uncertain resumption did not preserve published state");
    check(TestHdWallet::issue(imported, pass, receive, network).index == 2,
          "Resumed issuance used an earlier index");

    const auto first = TestHdWallet::issue(primary, pass, receive, network);
    const auto original = read_file(primary);
    TestHdWallet::backup(primary, pass, backup, alternate, network);
    check(read_file(primary) == original &&
          TestHdWallet::load(primary, pass, network) == HdWalletState{1, 0, false} &&
          TestHdWallet::load(backup, alternate, network) == HdWalletState{1, 0, true},
          "Private-test backup changed source or failed to suspend destination");
    rejects([&] { (void)TestHdWallet::begin_spend(backup, alternate, network); },
            "Backup reserved a new change owner");
    TestHdWallet::restore(backup, alternate, restored, pass, network);
    check(TestHdWallet::export_owners(restored, pass, receive, 0, 1, network).front() == first,
          "Restored private vault lost original owner");
    check(TestHdWallet::load(restored, pass, network).issuance_suspended,
          "Restore cleared issuance suspension");
    rejects([&] { TestHdWallet::restore(backup, alternate, primary, pass, network); },
            "Private restore replaced existing vault");
    auto damaged = read_file(restored);
    damaged.back() ^= 1;
    const auto corrupt = directory / "private-corrupt.chdi";
    wallet_file::write_private(corrupt, damaged);
    rejects([&] { TestHdWallet::resume_issuance(corrupt, pass, {1, 0}, network); },
            "Resumption accepted corrupted vault");
    std::array<Byte, hd_wallet_envelope::private_payload_bytes> malformed{};
    malformed.back() = 2;
    const auto invalid = directory / "private-invalid-flag.chdi";
    wallet_file::write_private(invalid, hd_wallet_envelope::seal(malformed, pass, network));
    rejects([&] { (void)TestHdWallet::load(invalid, pass, network); },
            "Accepted noncanonical authenticated suspension flag");
}

void test_bound_mutations(const std::filesystem::path& directory) {
    constexpr auto network = PRIVATE_TEST_NETWORK;
    const auto vault = directory / "bound.chdi";
    const auto foreign = directory / "bound-foreign.chdi";
    const auto backup = directory / "bound-backup.chdi";
    const auto pass = bytes(password);
    std::array<Byte, REGTEST_WALLET_ROOT_BYTES> root{};
    root[0] = 1;
    TestHdWallet::recover(vault, pass, root, {1, 1}, network);
    const auto earlier = TestHdWallet::snapshot(vault, pass, network);
    TestHdWallet::advance_recovery(vault, pass, {2, 1}, network, earlier.envelope);
    const auto current = TestHdWallet::snapshot(vault, pass, network);
    const auto original = read_file(vault);
    check(current.state == HdWalletState{2, 1, true} && current.anchor == earlier.anchor &&
          current.envelope != earlier.envelope, "Bound recovery did not preserve the wallet identity");

    root[0] = 2;
    TestHdWallet::recover(foreign, pass, root, {2, 1}, network);
    const auto foreign_original = read_file(foreign);
    // These digests represent a controller snapshot taken before another
    // process advanced the counters or replaced the source with a different vault.
    for (const auto& [source, stale] : std::array{
            std::pair{vault, earlier.envelope}, std::pair{foreign, current.envelope}}) {
        rejects([&] { TestHdWallet::backup(source, pass, backup, pass, network, stale); },
                "Stale binding published a backup");
        rejects([&] { TestHdWallet::advance_recovery(source, pass, {3, 2}, network, stale); },
                "Stale binding advanced recovery");
        rejects([&] { TestHdWallet::resume_issuance(source, pass, {3, 2}, network, stale); },
                "Stale binding resumed issuance");
        check(!std::filesystem::exists(backup) && read_file(vault) == original &&
              read_file(foreign) == foreign_original, "Rejected binding changed a vault or published a backup");
    }
    TestHdWallet::backup(vault, pass, backup, pass, network, current.envelope);
    const auto backed_up = TestHdWallet::snapshot(backup, pass, network);
    check(backed_up.anchor == current.anchor && backed_up.state == current.state &&
          read_file(vault) == original, "Bound backup lost the authenticated snapshot");
    TestHdWallet::resume_issuance(vault, pass, {2, 1}, network, current.envelope);
    const auto active = TestHdWallet::snapshot(vault, pass, network);
    const auto active_bytes = read_file(vault);
    rejects([&] { (void)TestHdWallet::issue(vault, pass, receive, network, current.envelope); },
            "Stale binding issued an address");
    check(read_file(vault) == active_bytes && active.state == HdWalletState{2, 1, false},
          "Rejected issuance changed the resumed vault");
    check(TestHdWallet::issue(vault, pass, receive, network, active.envelope).index == 2,
          "Bound issuance did not preserve the next index");
}
} // namespace

#ifdef _WIN32
int wmain(int argc, wchar_t** argv) {
    try {
        if (argc == 3) {
            crash_at = static_cast<Event>(std::stoi(argv[1]));
            const Hooks hooks{.event = crash_on_event};
            const ActiveHooks active(hooks);
            (void)Wallet::issue(argv[2], bytes(password), receive);
            return 90;
        }
        test_executable = std::filesystem::absolute(argv[0]);
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
#else
int main() {
#endif
    try {
        TemporaryDirectory temp;
        test_recovery(temp.path);
        test_import_and_corruption(temp.path);
        test_publication(temp.path);
        test_spend_session(temp.path);
        test_spend_bounds(temp.path);
        test_spend_publication(temp.path);
        test_private_profile(temp.path);
        test_bound_mutations(temp.path);
        std::cout << "Deterministic wallet recovery and publication checks passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
