// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "cupid/crypto.hpp"
#include "cupid/storage.hpp"
#include "wallet_file.hpp"
#include "wallet_file_hooks.hpp"
#include "data/wallet_v1_fixture.hpp"
#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#ifdef __APPLE__
#include <membership.h>
#include <sys/acl.h>
#include <sys/mount.h>
#endif

namespace {
using namespace cupid;
using wallet_file::testing::Event;
using wallet_file::testing::Hooks;
std::size_t checks = 0;

void check(bool condition, const char* message) {
    ++checks;
    if (!condition) throw Error(message);
}

template <class Action> std::string rejects(Action action) {
    try { action(); }
    catch (const Error& error) { ++checks; return error.what(); }
    throw Error("Expected wallet operation to fail");
}

struct TemporaryDirectory {
    std::filesystem::path path;
    TemporaryDirectory() {
        auto pattern = (std::filesystem::temp_directory_path() / "cupid-wallet-io-XXXXXX").string();
        check(::mkdtemp(pattern.data()) != nullptr, "Cannot create private test directory");
        path = pattern;
    }
    ~TemporaryDirectory() {
        std::error_code error;
        std::filesystem::remove_all(path, error);
    }
};

Bytes read_bytes(const std::filesystem::path& path) {
    std::ifstream stream(path, std::ios::binary);
    check(stream.is_open(), "Cannot open test file");
    return Bytes(std::istreambuf_iterator<char>(stream), {});
}

std::size_t temporaries(const std::filesystem::path& directory) {
    std::size_t count = 0;
    for (const auto& item : std::filesystem::directory_iterator(directory)) {
        if (item.path().filename().string().starts_with(".cupid-wallet-")) {
            struct stat info{};
            check(::lstat(item.path().c_str(), &info) == 0 && S_ISREG(info.st_mode) &&
                  info.st_uid == ::geteuid() && (info.st_mode & 0777) == 0600,
                  "Interrupted operation left an unsafe temporary file");
            ++count;
        }
    }
    return count;
}

enum class Fault { none, short_interrupt, write, file_sync, close_io, close_interrupt,
                   publish, directory_sync, readback, damaged_write, staged_read };
struct Injection {
    Fault fault = Fault::none;
    std::size_t writes = 0;
    bool reached = false;
    int reused = -1;
    bool crash = false;
    Event stop = Event::temporary_created;
};
Injection injection;

ssize_t test_write(int fd, const void* data, std::size_t size) {
    ++injection.writes;
    if (injection.fault == Fault::short_interrupt && injection.writes == 1) {
        injection.reached = true; errno = EINTR; return -1;
    }
    if (injection.fault == Fault::write && injection.writes > 1) {
        injection.reached = true; errno = ENOSPC; return -1;
    }
    if (injection.fault == Fault::damaged_write) {
        const auto* start = static_cast<const Byte*>(data);
        Bytes damaged(start, start + size);
        damaged.back() ^= 1;
        injection.reached = true;
        return ::write(fd, damaged.data(), damaged.size());
    }
    if (injection.fault == Fault::short_interrupt || injection.fault == Fault::write || injection.crash)
        size = std::min(size, std::size_t{7});
    return ::write(fd, data, size);
}

ssize_t test_read(int fd, void* data, std::size_t size) {
    if (injection.fault == Fault::readback ||
        (injection.fault == Fault::staged_read && injection.writes != 0)) {
        injection.reached = true; errno = EIO; return -1;
    }
    return ::read(fd, data, size);
}

bool fail_sync(bool directory) {
    const auto fault = directory ? Fault::directory_sync : Fault::file_sync;
    if (injection.fault != fault) return false;
    injection.reached = true;
    return true;
}

int test_close(int fd) {
    const auto result = ::close(fd);
    if (result != 0) return result;
    if (injection.fault == Fault::close_io || injection.fault == Fault::close_interrupt) {
        injection.reached = true;
        // Reuse the released descriptor. An erroneous destructor retry would
        // close this unrelated descriptor and fail the parent-side assertion.
        injection.reused = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
        if (injection.reused != fd) ::_exit(97);
        errno = injection.fault == Fault::close_io ? EIO : EINTR;
        return -1;
    }
    return 0;
}

int test_publish(int, const char*, const char*) {
    injection.reached = true; errno = EIO; return -1;
}

void test_event(Event event) {
    if (injection.crash && event == injection.stop) ::_exit(88);
}

struct ActiveHooks {
    Hooks hooks{test_write, test_read, fail_sync, test_close, nullptr, test_event};
    explicit ActiveHooks(Fault fault) {
        injection = {};
        injection.fault = fault;
        if (fault == Fault::publish) hooks.publish = test_publish;
        wallet_file::testing::set_hooks(&hooks);
    }
    ~ActiveHooks() { wallet_file::testing::set_hooks(nullptr); }
};

void require_key(const std::filesystem::path& path, const Bytes& password, const Bytes& public_key) {
    const auto key = KeyPair::load_encrypted(path, password);
    check(key.public_key() == public_key, "Recovered wallet has a different public key");
    const Bytes message{'r','e','c','o','v','e','r',0,0xff};
    check(verify_signature(public_key, key.sign(message), message), "Recovered wallet cannot sign");
}

void file_failures(const std::filesystem::path& base, const Bytes& encoded,
                   const Bytes& password, const Bytes& public_key) {
    const auto source = base / "public-source.cpw";
    wallet_file::write_private(source, encoded);
    const auto key = KeyPair::load_encrypted(source, password);
    std::size_t number = 0;
    for (const auto fault : {Fault::write, Fault::file_sync, Fault::close_io,
                             Fault::close_interrupt, Fault::publish, Fault::directory_sync}) {
        const auto directory = base / ("failure-" + std::to_string(number++));
        create_directories_durable(directory);
        const auto path = directory / "wallet.cpw";
        std::string error;
        {
            ActiveHooks hooks(fault);
            error = rejects([&] { wallet_file::write_private(path, encoded); });
            check(injection.reached, "Requested file failure did not occur");
            if (injection.reused >= 0) {
                check(::fcntl(injection.reused, F_GETFD) >= 0, "A released close descriptor was retried");
                check(::close(injection.reused) == 0, "Cannot close reused test descriptor");
            }
        }
        if (fault == Fault::directory_sync) {
            check(error.find("directory could not be flushed") != std::string::npos,
                  "Post-publication failure lost its durability warning");
            check(read_bytes(path) == encoded, "Post-publication failure changed final bytes");
            require_key(path, password, public_key);
        } else {
            check(!std::filesystem::exists(path), "Pre-publication failure created the final name");
        }
        check(temporaries(directory) == 0, "Ordinary failure left a temporary file");
        check(read_bytes(source) == encoded, "A failed publication changed the source backup");
    }

    const auto short_path = base / "short-writes.cpw";
    {
        ActiveHooks hooks(Fault::short_interrupt);
        wallet_file::write_private(short_path, encoded);
        check(injection.reached && injection.writes > 2, "Short/interrupted write control was not exercised");
    }
    check(read_bytes(short_path) == encoded, "Short/interrupted writes changed serialized bytes");
    require_key(short_path, password, public_key);
    rejects([&] { wallet_file::write_private(short_path, Bytes{1,2,3}); });
    check(read_bytes(short_path) == encoded, "Existing destination was replaced");

    for (const auto fault : {Fault::readback, Fault::damaged_write}) {
        const auto path = base / ("readback-" + std::to_string(number++) + ".cpw");
        {
            ActiveHooks hooks(fault);
            const auto error = rejects([&] { key.save_encrypted(path, password); });
            check(injection.reached && error.find("published but verification failed") != std::string::npos,
                  "Encrypted publication did not report failed readback");
        }
        check(std::filesystem::is_regular_file(path), "Readback failure deleted the published wallet");
        if (fault == Fault::readback) require_key(path, password, public_key);
        else rejects([&] { (void)KeyPair::load_encrypted(path, password); });
        check(read_bytes(source) == encoded, "Readback failure changed the source backup");
    }
}

void process_interruption(const std::filesystem::path& base, const Bytes& encoded,
                          const Bytes& password, const Bytes& public_key) {
    std::size_t number = 0;
    for (const auto point : {Event::temporary_created, Event::write_progress, Event::file_synced,
                             Event::file_closed, Event::published, Event::directory_synced}) {
        const auto directory = base / ("interrupted-" + std::to_string(number++));
        create_directories_durable(directory);
        const auto path = directory / "wallet.cpw";
        const auto child = ::fork();
        check(child >= 0, "Cannot fork publication test");
        if (child == 0) {
            try {
                ActiveHooks hooks(Fault::none);
                injection.crash = true;
                injection.stop = point;
                wallet_file::write_private(path, encoded);
            } catch (...) { ::_exit(96); }
            ::_exit(99);
        }
        int status = 0;
        check(::waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 88,
              "Child did not stop at the requested publication boundary");
        const bool published = point == Event::published || point == Event::directory_synced;
        check(std::filesystem::exists(path) == published, "Interrupted publication has an unexpected final name");
        check(temporaries(directory) == (published ? 0U : 1U), "Unexpected interrupted temporary-file state");
        if (published) {
            check(read_bytes(path) == encoded, "Published interrupted wallet is incomplete");
            require_key(path, password, public_key);
        }
    }
}

void restored_publication(const std::filesystem::path& base, const Bytes& encoded,
                          const Bytes& password, const Bytes& public_key) {
    create_directories_durable(base);
    const auto backup = base / "preserved-source.cpw";
    wallet_file::write_private(backup, encoded);
    const auto source = KeyPair::load_encrypted(backup, password);
    const auto seed = source.recovery_seed();
    check(seed && seed->valid(), "Public wallet fixture did not retain its seed");
    const auto owner = key_commitment(public_key);
    const auto restored = KeyPair::from_seed(*seed, owner);
    check(restored.public_key() == public_key, "Seed restore changed the public fixture identity");

    auto wrong_owner = owner;
    wrong_owner[0] ^= 1;
    const auto rejected = base / "wrong-owner.cpw";
    rejects([&] { KeyPair::from_seed(*seed, wrong_owner).save_encrypted(rejected, password); });
    check(!std::filesystem::exists(rejected), "Wrong seed identity published a wallet");
    check(read_bytes(backup) == encoded, "Rejected seed identity changed the backup");

    std::size_t number = 0;
    for (const auto fault : {Fault::write, Fault::file_sync, Fault::close_io, Fault::close_interrupt,
                             Fault::publish, Fault::directory_sync, Fault::readback, Fault::damaged_write}) {
        const auto directory = base / ("restored-failure-" + std::to_string(number++));
        create_directories_durable(directory);
        const auto path = directory / "wallet.cpw";
        std::string error;
        {
            ActiveHooks hooks(fault);
            error = rejects([&] { restored.save_encrypted(path, password); });
            check(injection.reached, "Restored-key publication did not reach the requested failure");
            if (injection.reused >= 0) {
                check(::fcntl(injection.reused, F_GETFD) >= 0, "Restored-key close was retried");
                check(::close(injection.reused) == 0, "Cannot close restored-key test descriptor");
            }
        }
        const bool published = fault == Fault::directory_sync || fault == Fault::readback ||
                               fault == Fault::damaged_write;
        check(std::filesystem::exists(path) == published, "Restored-key failure changed publication state");
        if (published) {
            check(error.find(fault == Fault::directory_sync ? "directory could not be flushed" :
                             "published but verification failed") != std::string::npos,
                  "Restored-key error omitted publication uncertainty");
            if (fault == Fault::damaged_write)
                rejects([&] { (void)KeyPair::load_encrypted(path, password); });
            else
                require_key(path, password, public_key);
        }
        check(temporaries(directory) == 0, "Restored-key ordinary failure left a temporary file");
        check(read_bytes(backup) == encoded, "Restored-key failure changed its source backup");
    }

    const auto completed = base / "restored-complete.cpw";
    {
        ActiveHooks hooks(Fault::short_interrupt);
        restored.save_encrypted(completed, password);
        check(injection.reached && injection.writes > 2, "Restored-key short-write control was not reached");
    }
    require_key(completed, password, public_key);
    const auto complete_bytes = read_bytes(completed);
    rejects([&] { restored.save_encrypted(completed, password); });
    check(read_bytes(completed) == complete_bytes, "Restored key replaced an existing encrypted wallet");

    for (const auto point : {Event::temporary_created, Event::write_progress, Event::file_synced,
                             Event::file_closed, Event::published, Event::directory_synced}) {
        const auto directory = base / ("restored-interruption-" + std::to_string(number++));
        create_directories_durable(directory);
        const auto path = directory / "wallet.cpw";
        const auto child = ::fork();
        check(child >= 0, "Cannot fork restored-key publication test");
        if (child == 0) {
            try {
                const auto child_key = KeyPair::from_seed(*seed, owner);
                ActiveHooks hooks(Fault::none);
                injection.crash = true;
                injection.stop = point;
                child_key.save_encrypted(path, password);
            } catch (...) { ::_exit(96); }
            ::_exit(99);
        }
        int status = 0;
        check(::waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 88,
              "Restored-key child missed the requested publication boundary");
        const bool published = point == Event::published || point == Event::directory_synced;
        check(std::filesystem::exists(path) == published, "Interrupted seed restore has an unexpected final name");
        check(temporaries(directory) == (published ? 0U : 1U), "Interrupted seed restore has unexpected temporary files");
        if (published) {
            require_key(path, password, public_key);
            const auto reloaded = KeyPair::load_encrypted(path, password);
            const auto retained = reloaded.recovery_seed();
            check(retained && std::equal(retained->bytes().begin(), retained->bytes().end(), seed->bytes().begin()),
                  "Interrupted published seed restore lost its retained seed");
        }
        check(read_bytes(backup) == encoded, "Interrupted seed restore changed its source backup");
    }
}

void rotation_tests(const std::filesystem::path& base, const Bytes& encoded,
                    const Bytes& password, const Bytes& public_key) {
    const std::string next_text = "a different disposable passphrase";
    const Bytes next(next_text.begin(), next_text.end());
    const auto owner = key_commitment(public_key);
    std::size_t number = 0;
    for (const auto fault : {Fault::write, Fault::file_sync, Fault::close_io,
                             Fault::close_interrupt, Fault::publish, Fault::directory_sync,
                             Fault::readback, Fault::damaged_write, Fault::staged_read}) {
        const auto directory = base / ("rotation-failure-" + std::to_string(number++));
        const wallet_file::Lock lock(directory);
        const auto path = directory / "wallet.cpw";
        wallet_file::write_private(path, encoded);
        std::string error;
        {
            ActiveHooks hooks(fault);
            error = rejects([&] { (void)KeyPair::rotate_encrypted(path, password, next); });
            check(injection.reached, "Requested rotation failure did not occur");
            if (injection.reused >= 0) {
                check(::fcntl(injection.reused, F_GETFD) >= 0, "Rotation retried close");
                check(::close(injection.reused) == 0, "Cannot close reused test descriptor");
            }
        }
        if (fault == Fault::directory_sync) {
            check(error.find("directory could not be flushed") != std::string::npos,
                  "Rotation omitted durability uncertainty");
            require_key(path, next, public_key);
            rejects([&] { (void)KeyPair::load_encrypted(path, password); });
        } else {
            check(read_bytes(path) == encoded, "Prepublication rotation failure replaced the wallet");
            require_key(path, password, public_key);
        }
        check(temporaries(directory) == 0, "Ordinary rotation failure left a temporary file");
    }

    for (const auto point : {Event::temporary_created, Event::write_progress, Event::file_synced,
                             Event::file_closed, Event::published, Event::directory_synced}) {
        const auto directory = base / ("rotation-interruption-" + std::to_string(number++));
        create_directories_durable(directory);
        const auto path = directory / "wallet.cpw";
        wallet_file::write_private(path, encoded);
        const auto child = ::fork();
        check(child >= 0, "Cannot fork rotation test");
        if (child == 0) {
            try {
                const wallet_file::Lock lock(directory);
                ActiveHooks hooks(Fault::none);
                injection.crash = true;
                injection.stop = point;
                (void)KeyPair::rotate_encrypted(path, password, next);
            } catch (...) { ::_exit(96); }
            ::_exit(99);
        }
        int status = 0;
        check(::waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 88,
              "Child missed the requested rotation boundary");
        const bool published = point == Event::published || point == Event::directory_synced;
        check(temporaries(directory) == (published ? 0U : 1U), "Unexpected rotation temporary files");
        if (!published) check(read_bytes(path) == encoded, "Interrupted rotation changed old bytes");
        require_key(path, published ? next : password, public_key);
    }

    const auto directory = base / "rotation-success";
    const wallet_file::Lock lock(directory);
    const auto path = directory / "wallet.cpw";
    wallet_file::write_private(path, encoded);
    const auto old_seed = KeyPair::load_encrypted(path, password).recovery_seed();
    rejects([&] { (void)KeyPair::rotate_encrypted(path, next, password); });
    rejects([&] { (void)KeyPair::rotate_encrypted(path, password, Bytes{1}); });
    check(read_bytes(path) == encoded, "Rejected rotation changed the wallet");
    {
        ActiveHooks hooks(Fault::short_interrupt);
        check(KeyPair::rotate_encrypted(path, password, next) == owner, "Rotation changed owner");
        check(injection.reached, "Rotation missed short/interrupted writes");
    }
    const auto rotated = read_bytes(path);
    check(rotated.size() == encoded.size(), "Rotation changed the encoded payload length");
    check(!std::equal(encoded.begin() + 8, encoded.begin() + 24, rotated.begin() + 8),
          "Rotation reused the salt");
    check(!std::equal(encoded.begin() + 24, encoded.begin() + 36, rotated.begin() + 24),
          "Rotation reused the nonce");
    require_key(path, next, public_key);
    rejects([&] { (void)KeyPair::load_encrypted(path, password); });
    const auto new_seed = KeyPair::load_encrypted(path, next).recovery_seed();
    check(old_seed && new_seed &&
          std::equal(old_seed->bytes().begin(), old_seed->bytes().end(), new_seed->bytes().begin()),
          "Rotation did not preserve the retained seed");
    check(temporaries(directory) == 0, "Successful rotation left a temporary file");

    rejects([&] { wallet_file::replace_private(path, encoded, encoded); });
    check(read_bytes(path) == rotated, "Stale authenticated bytes replaced the active wallet");
    const auto missing = directory / "missing.cpw";
    rejects([&] { wallet_file::replace_private(missing, encoded, rotated); });
    check(!std::filesystem::exists(missing), "Replacement created a missing wallet");
    const auto linked = directory / "linked.cpw";
    std::filesystem::create_symlink(path, linked);
    rejects([&] { wallet_file::replace_private(linked, rotated, encoded); });
    check(std::filesystem::is_symlink(linked) && read_bytes(path) == rotated,
          "Replacement changed a symbolic link or its target");
    std::filesystem::remove(linked);
    std::filesystem::create_hard_link(path, linked);
    rejects([&] { wallet_file::replace_private(path, rotated, encoded); });
    check(read_bytes(linked) == rotated && read_bytes(path) == rotated,
          "Replacement changed a multiply linked wallet");
    check(temporaries(directory) == 0, "Rejected replacement left temporary files");
}

void lock_tests(const std::filesystem::path& base) {
    const auto directory = base / "nested" / "wallet";
    ino_t inode = 0;
    {
        const wallet_file::Lock lock(directory);
        struct stat info{};
        check(::stat(directory.c_str(), &info) == 0 && (info.st_mode & 0777) == 0700,
              "New wallet directory is not private");
        check(::stat((directory / ".wallet.lock").c_str(), &info) == 0, "Wallet lock was not created");
        inode = info.st_ino;
        const auto child = ::fork();
        check(child >= 0, "Cannot fork wallet lock test");
        if (child == 0) {
            try { const wallet_file::Lock second(directory); }
            catch (const Error&) { ::_exit(88); }
            ::_exit(99);
        }
        int status = 0;
        check(::waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 88,
              "Concurrent wallet operation acquired the same lock");
    }
    check(::chmod(directory.c_str(), 0750) == 0, "Cannot prepare existing directory permissions");
    {
        const wallet_file::Lock lock(directory);
        struct stat info{};
        check(::stat(directory.c_str(), &info) == 0 && (info.st_mode & 0777) == 0750,
              "Opening a wallet changed existing directory permissions");
        check(::stat((directory / ".wallet.lock").c_str(), &info) == 0 && info.st_ino == inode,
              "Wallet lock identity changed across operations");
    }
    check(std::filesystem::exists(directory / ".wallet.lock"), "Wallet lock was unlinked");

    for (const auto kind : {"symlink", "hardlink", "fifo", "permissions"}) {
        const auto unsafe = base / kind;
        create_directories_durable(unsafe);
        const auto name = unsafe / ".wallet.lock";
        const auto target = unsafe / "preserved";
        write_file_new(target, Bytes{1,2,3});
        if (std::string_view(kind) == "symlink") std::filesystem::create_symlink(target, name);
        else if (std::string_view(kind) == "hardlink") std::filesystem::create_hard_link(target, name);
        else if (std::string_view(kind) == "fifo") check(::mkfifo(name.c_str(), 0600) == 0, "Cannot create FIFO lock");
        else {
            write_file_new(name, Bytes{4,5,6});
            check(::chmod(name.c_str(), 0644) == 0, "Cannot set unsafe lock permissions");
        }
        rejects([&] { const wallet_file::Lock lock(unsafe); });
        check(read_bytes(target) == Bytes({1,2,3}), "Rejected lock changed existing data");
    }
}
void private_record_removal(const std::filesystem::path& directory) {
    const wallet_file::Lock lock(directory);
    const auto path = directory / "pending-record";
    const Bytes original{1, 2, 3};
    const Bytes replacement{4, 5, 6};
    std::array<Byte, 4> bytes{};
    check(!wallet_file::read_private_if_exists(path, bytes, 3), "optional read reports absent record");
    wallet_file::write_private(path, original);
    check(wallet_file::read_private_if_exists(path, bytes, 3) == original.size() &&
          std::equal(original.begin(), original.end(), bytes.begin()), "optional read returns expected record");
    {
        ActiveHooks hooks(Fault::directory_sync);
        rejects([&] { wallet_file::remove_private(path, original); });
        check(injection.reached && !std::filesystem::exists(path),
              "record removal reports a directory flush failure after unlink");
    }
    wallet_file::write_private(path, replacement);
    rejects([&] { wallet_file::remove_private(path, original); });
    check(read_bytes(path) == replacement, "retry preserves a newer record at the same path");
    wallet_file::remove_private(path, replacement);
    wallet_file::remove_private(path, replacement);
    check(!std::filesystem::exists(path), "expected record removal is safe to retry");
}

#ifdef __APPLE__
void add_access_grant(const std::filesystem::path& file, acl_perm_t permission) {
    auto list = ::acl_init(1);
    check(list != nullptr, "Cannot allocate test ACL");
    acl_entry_t entry;
    const auto added = ::acl_create_entry(&list, &entry);
    struct Cleanup {
        acl_t list;
        ~Cleanup() { ::acl_free(list); }
    } cleanup{list};
    check(added == 0, "Cannot create test ACL entry");
    uuid_t group;
    acl_permset_t permissions;
    check(::mbr_gid_to_uuid(::getegid(), group) == 0 &&
          ::acl_set_tag_type(entry, ACL_EXTENDED_ALLOW) == 0 &&
          ::acl_set_qualifier(entry, group) == 0 &&
          ::acl_get_permset(entry, &permissions) == 0 &&
          ::acl_add_perm(permissions, permission) == 0 &&
          ::acl_set_permset(entry, permissions) == 0 &&
          ::acl_set_file(file.c_str(), ACL_TYPE_EXTENDED, list) == 0,
          "Cannot install test ACL grant");
}

void acl_tests(const std::filesystem::path& directory) {
    const Bytes record{1, 2, 3};
    const auto file = directory / "with-acl";
    wallet_file::write_private(file, record);
    add_access_grant(file, ACL_READ_DATA);
    struct stat info{};
    check(::stat(file.c_str(), &info) == 0 && (info.st_mode & 0777) == 0600,
          "ACL fixture must retain a private BSD mode");
    std::array<Byte, 4> bytes{};
    check(rejects([&] { wallet_file::read_private(file, bytes, 3); }).find("access control") != std::string::npos,
          "Wallet read did not reject a file ACL grant");
    check(rejects([&] { wallet_file::replace_private(file, record, Bytes{4, 5, 6}); }).find("access control") !=
              std::string::npos && read_bytes(file) == record,
          "Wallet replacement did not preserve the file with an ACL grant");
    const auto shared = directory / "with-directory-acl";
    create_directories_durable(shared);
    add_access_grant(shared, ACL_ADD_FILE);
    check(::stat(shared.c_str(), &info) == 0 && (info.st_mode & 0777) == 0700,
          "ACL directory fixture must retain a private BSD mode");
    const auto destination = shared / "wallet";
    check(rejects([&] { wallet_file::write_private(destination, record); }).find("access control") != std::string::npos,
          "Publication accepted a wallet directory ACL grant");
    rejects([&] { const wallet_file::Lock lock(shared); });
    check(std::filesystem::is_empty(shared), "Rejection left wallet files in a directory with an ACL grant");
}
#endif
} // namespace

int main() {
    try {
        TemporaryDirectory directory;
#ifdef __APPLE__
        struct statfs filesystem{};
        check(::statfs(directory.path.c_str(), &filesystem) == 0, "Cannot identify wallet test filesystem");
        std::cout << "wallet_file: filesystem " << filesystem.f_fstypename << '\n';
        acl_tests(directory.path);
#endif
        const auto encoded = unhex(std::string(test_data::WALLET_V1_FILE_HEX));
        const auto public_key = unhex(std::string(test_data::WALLET_V1_PUBLIC_KEY_HEX));
        const Bytes password(test_data::WALLET_V1_PASSPHRASE.begin(), test_data::WALLET_V1_PASSPHRASE.end());
        file_failures(directory.path, encoded, password, public_key);
        process_interruption(directory.path, encoded, password, public_key);
        restored_publication(directory.path / "seed-recovery", encoded, password, public_key);
        rotation_tests(directory.path, encoded, password, public_key);
        private_record_removal(directory.path / "submission-cleanup");
        lock_tests(directory.path);
        std::cout << "wallet_file: " << checks
                  << " checks passed; raw, seed-restored and rotation interruption boundaries\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "wallet_file: " << error.what() << '\n';
        return 1;
    }
}
