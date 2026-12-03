// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "cupid/crypto.hpp"
#include "data/wallet_v1_fixture.hpp"
#include "wallet_file.hpp"
#include "wallet_file_hooks.hpp"
#include "windows_wallet_fixture.hpp"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <sddl.h>
#include <openssl/rand.h>

#include <filesystem>
#include <iostream>

namespace {
using namespace cupid;
using wallet_file::testing::Event;
using wallet_file::testing::Hooks;
using std::filesystem::path;
std::size_t checks = 0;

void check(bool condition, const char* message) {
    ++checks;
    if (!condition) throw Error(message);
}

template<class Action> std::string rejects(Action action) {
    try { action(); }
    catch (const Error& error) { ++checks; return error.what(); }
    throw Error("Expected wallet operation to fail");
}

struct TestDirectory {
    path name;
    TestDirectory() {
        std::array<Byte, 16> random{};
        check(RAND_bytes(random.data(), static_cast<int>(random.size())) == 1, "Cannot generate test directory");
        name = std::filesystem::temp_directory_path() / ("cupid-win-wallet-" + hex(random));
        test_data::create_windows_wallet_fixture_directory(name);
    }
    ~TestDirectory() {
        std::error_code error;
        std::filesystem::remove_all(name, error);
    }
};

Bytes fixture() { return unhex(std::string(test_data::WALLET_V1_FILE_HEX)); }
Bytes passphrase() { return Bytes(test_data::WALLET_V1_PASSPHRASE.begin(), test_data::WALLET_V1_PASSPHRASE.end()); }

Bytes private_bytes(const path& file, std::size_t limit = 65536) {
    Bytes bytes(limit + 1);
    bytes.resize(wallet_file::read_private(file, bytes, limit));
    return bytes;
}

void require_key(const path& file, const Bytes& password) {
    const auto key = KeyPair::load_encrypted(file, password);
    check(key.public_key() == unhex(std::string(test_data::WALLET_V1_PUBLIC_KEY_HEX)),
          "Recovered wallet has a different public key");
    const Bytes message{0x42, 0x7f, 0};
    check(verify_signature(key.public_key(), key.sign(message), message), "Recovered wallet cannot sign");
}

std::vector<path> staging_files(const path& directory) {
    std::vector<path> result;
    for (const auto& item : std::filesystem::directory_iterator(directory))
        if (item.path().filename().native().starts_with(L".cupid-wallet-"))
            result.push_back(item.path());
    return result;
}

struct ActiveHooks {
    explicit ActiveHooks(const Hooks& hooks) { wallet_file::testing::set_hooks(&hooks); }
    ~ActiveHooks() { wallet_file::testing::set_hooks(nullptr); }
};

Event stop_at = Event::temporary_created;
bool fail_directory = false;
void interrupt(Event event) {
    if (event == stop_at) ExitProcess(88);
}
void fail_write(Event event) {
    if (event == Event::write_progress) throw Error("Injected incomplete write");
}
bool fail_sync(bool directory) { return directory == fail_directory; }

using test_data::run_windows_wallet_fixture_child;

void process_exits(const path& executable, const path& base) {
    const auto bytes = fixture();
    const Bytes prefix(bytes.begin(), bytes.begin() + 7);
    for (const auto event : {Event::temporary_created, Event::write_progress, Event::file_synced,
                             Event::published, Event::directory_synced}) {
        const auto point = std::to_wstring(static_cast<int>(event));
        for (bool replace : {false, true}) {
            const auto password = passphrase();
            const Bytes changed{'r','e','p','l','a','c','e','d','p','a','s','s','w','o','r','d'};
            const auto directory = base / ((replace ? L"replace-" : L"create-") + point);
            check(std::filesystem::create_directory(directory), "Cannot create interruption fixture directory");
            const auto file = directory / "wallet.cpw";
            if (replace) wallet_file::write_private(file, bytes);
            const auto command = (replace ? L"rotate " : L"create ") + point + L" \"" + file.native() + L"\"";
            check(run_windows_wallet_fixture_child(executable, command) == 88,
                  "Child failed to stop at the expected wallet boundary");
            const bool published = event == Event::published || event == Event::directory_synced;
            check(std::filesystem::exists(file) == (replace || published), "Interrupted final name is incorrect");
            const auto temporary = staging_files(directory);
            check(temporary.size() == (published ? 0U : 1U), "Interrupted temporary files are incorrect");
            if (event == Event::write_progress)
                check(std::filesystem::file_size(temporary.front()) == 7 &&
                      private_bytes(temporary.front()) == prefix,
                      "Partial staging data is wrong");
            if (replace && !published)
                check(private_bytes(file) == bytes, "Failed replacement changed original bytes");
            if (replace || published) require_key(file, replace && published ? changed : password);
        }
    }
}

void fault_tests(const path& directory) {
    const auto file = directory / "error.cpw";
    const auto bytes = fixture();
    {
        const Hooks hooks{.write_limit = 7, .event = fail_write};
        const ActiveHooks active(hooks);
        rejects([&] { wallet_file::write_private(file, bytes); });
        check(!std::filesystem::exists(file), "Failed partial write published a wallet");
        check(staging_files(directory).empty(), "Failed partial write left a staging file after cleanup");
    }
    for (bool after_publish : {false, true}) {
        fail_directory = after_publish;
        const Hooks hooks{.fail_sync = fail_sync};
        const ActiveHooks active(hooks);
        const auto error = rejects([&] { wallet_file::write_private(file, bytes); });
        check(std::filesystem::exists(file) == after_publish, "Failed flush changed publication state");
        check(staging_files(directory).empty(), "Failed flush left a staging file after cleanup");
        if (after_publish)
            check(error.find("preserve the file") != std::string::npos && private_bytes(file) == bytes,
                  "Directory flush failure did not retain the complete wallet and report uncertainty");
    }
    require_key(file, passphrase());
}

void grant_everyone(const path& file) {
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    check(ConvertStringSecurityDescriptorToSecurityDescriptorW(
              L"D:P(A;;FA;;;WD)", SDDL_REVISION_1, &descriptor, nullptr) != 0, "Cannot create public fixture DACL");
    const bool applied = SetFileSecurityW(file.c_str(), DACL_SECURITY_INFORMATION, descriptor) != 0;
    (void)LocalFree(descriptor);
    check(applied, "Cannot apply public fixture DACL");
}

void file_permissions_and_removal(const path& directory) {
    const auto file = directory / L"r\u00e9serve.cpw";
    const auto bytes = fixture();
    wallet_file::write_private(file, bytes);
    rejects([&] { wallet_file::write_private(file, Bytes{0, 1, 2}); });
    rejects([&] { wallet_file::replace_private(file, Bytes{0}, Bytes{1}); });
    rejects([&] { wallet_file::remove_private(file, Bytes{0}); });
    rejects([&] { (void)private_bytes(file, bytes.size() - 1); });
    auto alternate_stream = file;
    alternate_stream += L":alternate";
    rejects([&] { wallet_file::write_private(alternate_stream, bytes); });
    rejects([&] { wallet_file::write_private(directory / L"NUL.cpw", bytes); });
    {
        const auto handle = CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                        OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        check(handle != INVALID_HANDLE_VALUE, "Cannot hold competing wallet read handle");
        const std::unique_ptr<void, decltype(&CloseHandle)> reader(handle, CloseHandle);
        rejects([&] { wallet_file::replace_private(file, bytes, Bytes{1}); });
    }
    check(private_bytes(file) == bytes && staging_files(directory).empty(), "Rejected operations changed the fixture");

    const auto linked = directory / "hardlink.cpw";
    check(CreateHardLinkW(linked.c_str(), file.c_str(), nullptr) != 0, "Cannot create hard-link fixture");
    rejects([&] { (void)private_bytes(file); });
    rejects([&] { wallet_file::replace_private(file, bytes, Bytes{1}); });
    rejects([&] { wallet_file::remove_private(file, bytes); });
    check(std::filesystem::remove(linked), "Cannot remove disposable hard-link alias");
    check(private_bytes(file) == bytes, "Hard-link rejection changed the fixture");
    {
        const wallet_file::Lock lock(directory);
        fail_directory = true;
        const Hooks hooks{.fail_sync = fail_sync};
        const ActiveHooks active(hooks);
        rejects([&] { wallet_file::remove_private(file, bytes); });
        check(!std::filesystem::exists(file), "Post-removal flush failure restored the record");
    }
    wallet_file::remove_private(file, bytes);
    std::array<Byte, 8> buffer{};
    check(!wallet_file::read_private_if_exists(file, buffer, buffer.size() - 1), "Missing file was reported present");
    wallet_file::write_private(file, bytes);
    grant_everyone(file);
    rejects([&] { (void)private_bytes(file); });
    rejects([&] { wallet_file::replace_private(file, bytes, Bytes{1}); });
    rejects([&] { wallet_file::remove_private(file, bytes); });
    check(std::filesystem::file_size(file) == bytes.size(), "DACL rejection changed the fixture");

    const auto shared = directory / "shared";
    check(std::filesystem::create_directory(shared), "Cannot create shared fixture directory");
    grant_everyone(shared);
    rejects([&] { wallet_file::write_private(shared / "wallet.cpw", bytes); });
    rejects([&] { const wallet_file::Lock lock(shared); });
    check(std::filesystem::is_empty(shared), "Unsafe directory contains staged data");
}

void test_lock(const path& executable, const path& directory) {
    const auto command = L"lock \"" + directory.native() + L"\"";
    const auto ancestor = directory.parent_path();
    auto moved = ancestor;
    moved += L"-moved";
    {
        const wallet_file::Lock lock(directory);
        check(run_windows_wallet_fixture_child(executable, command) == 10,
              "A second process acquired an active wallet lock");
        check(MoveFileExW(ancestor.c_str(), moved.c_str(), 0) == 0,
              "An active wallet lock allowed its ancestor to be renamed");
    }
    check(std::filesystem::exists(directory / ".wallet.lock"), "Wallet lock file disappeared");
    check(run_windows_wallet_fixture_child(executable, command) == 0,
          "Wallet lock did not release when the handle closed");
    check(MoveFileExW(ancestor.c_str(), moved.c_str(), 0) != 0,
          "Wallet ancestor remained pinned after the last handle closed");
}
} // namespace

int wmain(int argc, wchar_t** argv) {
    try {
        if (argc == 3 && std::wstring_view(argv[1]) == L"lock") {
            try { const wallet_file::Lock lock(argv[2]); }
            catch (const Error&) { return 10; }
            return 0;
        }
        if (argc == 4) {
            stop_at = static_cast<Event>(std::stoi(argv[2]));
            const Hooks hooks{.write_limit = 7, .event = interrupt};
            const ActiveHooks active(hooks);
            if (std::wstring_view(argv[1]) == L"rotate") {
                const Bytes changed{'r','e','p','l','a','c','e','d','p','a','s','s','w','o','r','d'};
                const path file(argv[3]);
                const wallet_file::Lock lock(file.parent_path());
                (void)KeyPair::rotate_encrypted(file, passphrase(), changed);
            } else {
                wallet_file::write_private(argv[3], fixture());
            }
            return 99;
        }
        const TestDirectory directory;
        const auto executable = std::filesystem::absolute(argv[0]);
        process_exits(executable, directory.name);
        fault_tests(directory.name);
        file_permissions_and_removal(directory.name);
        test_lock(executable, directory.name / "new" / "wallet");
        std::cout << "Windows wallet file: " << checks << " NTFS checks passed\n";
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
