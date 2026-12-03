// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "wallet_file.hpp"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <aclapi.h>
#include <openssl/rand.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string_view>
#include <utility>

#ifdef CUPID_WALLET_FILE_TESTING
#include "wallet_file_hooks.hpp"
#endif

namespace cupid::wallet_file {
namespace {
constexpr DWORD directory_flags = FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT;
constexpr DWORD share_without_delete = FILE_SHARE_READ | FILE_SHARE_WRITE;
constexpr std::size_t max_filename_units = 255;
constexpr std::size_t io_chunk_bytes = 1024 * 1024;

#ifdef CUPID_WALLET_FILE_TESTING
const testing::Hooks* hooks = nullptr;
#define WALLET_EVENT(point) do { if (hooks && hooks->event) hooks->event(testing::Event::point); } while (false)
#else
#define WALLET_EVENT(point) static_cast<void>(0)
#endif

class Handle {
public:
    explicit Handle(HANDLE handle = INVALID_HANDLE_VALUE) : handle_(handle) {}
    ~Handle() { if (*this) (void)CloseHandle(handle_); }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    Handle(Handle&& other) noexcept : handle_(other.release()) {}
    explicit operator bool() const { return handle_ && handle_ != INVALID_HANDLE_VALUE; }
    HANDLE get() const { return handle_; }
    HANDLE release() { return std::exchange(handle_, INVALID_HANDLE_VALUE); }
    void close_checked(const char* message) {
        if (!CloseHandle(release())) throw Error(message);
    }
private:
    HANDLE handle_;
};

struct LocalDeleter {
    void operator()(void* pointer) const noexcept { if (pointer) (void)LocalFree(pointer); }
};

bool trusted_system_sid(PSID sid) {
    return IsWellKnownSid(sid, WinLocalSystemSid) || IsWellKnownSid(sid, WinBuiltinAdministratorsSid);
}

class User {
public:
    User() {
        HANDLE raw_token = nullptr;
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &raw_token))
            throw Error("Cannot determine the wallet file owner");
        const Handle token(raw_token);
        DWORD size = 0;
        (void)GetTokenInformation(token.get(), TokenUser, nullptr, 0, &size);
        data_.resize(size);
        if (size == 0 || !GetTokenInformation(token.get(), TokenUser, data_.data(), size, &size))
            throw Error("Cannot determine the wallet file owner");
    }
    PSID sid() const { return reinterpret_cast<const TOKEN_USER*>(data_.data())->User.Sid; }
private:
    Bytes data_;
};

class OwnerAttributes {
public:
    explicit OwnerAttributes(PSID user) {
        EXPLICIT_ACCESSW access{};
        access.grfAccessPermissions = FILE_ALL_ACCESS;
        access.grfAccessMode = SET_ACCESS;
        access.grfInheritance = NO_INHERITANCE;
        access.Trustee.TrusteeForm = TRUSTEE_IS_SID;
        access.Trustee.TrusteeType = TRUSTEE_IS_USER;
        access.Trustee.ptstrName = static_cast<LPWSTR>(user);
        PACL raw_acl = nullptr;
        if (SetEntriesInAclW(1, &access, nullptr, &raw_acl) != ERROR_SUCCESS)
            throw Error("Cannot create owner-only wallet permissions");
        acl_.reset(raw_acl);
        if (!InitializeSecurityDescriptor(&descriptor_, SECURITY_DESCRIPTOR_REVISION) ||
            !SetSecurityDescriptorOwner(&descriptor_, user, FALSE) ||
            !SetSecurityDescriptorDacl(&descriptor_, TRUE, raw_acl, FALSE) ||
            !SetSecurityDescriptorControl(&descriptor_, SE_DACL_PROTECTED, SE_DACL_PROTECTED))
            throw Error("Cannot create owner-only wallet permissions");
    }
    SECURITY_ATTRIBUTES* get() { return &attributes_; }
private:
    std::unique_ptr<void, LocalDeleter> acl_;
    SECURITY_DESCRIPTOR descriptor_{};
    SECURITY_ATTRIBUTES attributes_{sizeof(SECURITY_ATTRIBUTES), &descriptor_, FALSE};
};

class Permissions {
public:
    Permissions(HANDLE file, PSID user, bool directory = false) {
        PSECURITY_DESCRIPTOR raw = nullptr;
        PSID owner = nullptr;
        const auto status = GetSecurityInfo(file, SE_FILE_OBJECT,
            OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION, &owner, nullptr, &acl_, nullptr, &raw);
        descriptor_.reset(raw);
        if (status != ERROR_SUCCESS || !owner || !acl_ ||
            (!EqualSid(owner, user) && !(directory && trusted_system_sid(owner))))
            throw Error(directory ? "Wallet directory must have a DACL and a trusted owner" :
                                    "Wallet file must have a DACL and be owned by the current user");
    }
    WORD count() const { return acl_->AceCount; }
    void* ace(DWORD index) const {
        void* raw = nullptr;
        if (!GetAce(acl_, index, &raw)) throw Error("Cannot inspect wallet permissions");
        return raw;
    }
    bool protected_dacl() const {
        SECURITY_DESCRIPTOR_CONTROL control{};
        DWORD revision{};
        return GetSecurityDescriptorControl(descriptor_.get(), &control, &revision) &&
               (control & SE_DACL_PROTECTED) != 0;
    }
private:
    std::unique_ptr<void, LocalDeleter> descriptor_;
    PACL acl_ = nullptr;
};

BY_HANDLE_FILE_INFORMATION file_info(HANDLE file, bool directory) {
    BY_HANDLE_FILE_INFORMATION info{};
    if (GetFileType(file) != FILE_TYPE_DISK || !GetFileInformationByHandle(file, &info) ||
        (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0 ||
        ((info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) != directory)
        throw Error(directory ? "Wallet parent must be a regular directory" :
                                "Wallet must be a regular file");
    return info;
}

void check_private_file(HANDLE file, PSID user) {
    if (file_info(file, false).nNumberOfLinks != 1)
        throw Error("Wallet file must have a single link");
    const Permissions permissions(file, user);
    if (permissions.count() != 1 || !permissions.protected_dacl())
        throw Error("Wallet permissions must grant access only to the current user");
    auto* entry = static_cast<ACCESS_ALLOWED_ACE*>(permissions.ace(0));
    if (entry->Header.AceType != ACCESS_ALLOWED_ACE_TYPE ||
        (entry->Header.AceFlags & INHERIT_ONLY_ACE) != 0 || !EqualSid(&entry->SidStart, user))
        throw Error("Wallet permissions must grant access only to the current user");
}

void check_directory_permissions(HANDLE directory, PSID user) {
    const Permissions permissions(directory, user, true);
    constexpr DWORD write_access = GENERIC_ALL | GENERIC_WRITE | FILE_WRITE_DATA | FILE_APPEND_DATA |
        FILE_WRITE_EA | FILE_WRITE_ATTRIBUTES | FILE_DELETE_CHILD | DELETE | WRITE_DAC | WRITE_OWNER;
    for (DWORD i = 0; i < permissions.count(); ++i) {
        auto* header = static_cast<ACE_HEADER*>(permissions.ace(i));
        if (header->AceType == ACCESS_DENIED_ACE_TYPE || (header->AceFlags & INHERIT_ONLY_ACE) != 0)
            continue;
        if (header->AceType == ACCESS_ALLOWED_ACE_TYPE) {
            auto* entry = reinterpret_cast<ACCESS_ALLOWED_ACE*>(header);
            auto* sid = &entry->SidStart;
            if ((entry->Mask & write_access) == 0 || EqualSid(sid, user) || trusted_system_sid(sid))
                continue;
        }
        throw Error("Wallet directory permissions must restrict changes to the owner and system administrators");
    }
}

std::wstring volume_path(HANDLE file) {
    const DWORD flags = FILE_NAME_NORMALIZED | VOLUME_NAME_GUID;
    const auto size = GetFinalPathNameByHandleW(file, nullptr, 0, flags);
    if (size == 0) throw Error("Wallet storage requires a local volume");
    std::wstring path(size, L'\0');
    const auto written = GetFinalPathNameByHandleW(file, path.data(), size, flags);
    if (written == 0 || written >= size) throw Error("Cannot resolve the wallet path");
    path.resize(written);
    return path;
}

void check_filesystem(HANDLE file) {
    wchar_t filesystem[16]{};
    if (!GetVolumeInformationByHandleW(file, nullptr, 0, nullptr, nullptr, nullptr,
                                      filesystem, static_cast<DWORD>(std::size(filesystem))) ||
        std::wstring_view(filesystem) != L"NTFS")
        throw Error("Windows wallet storage requires local NTFS");
}

class Directory {
public:
    Directory(Handle root, PSID user) : root_(std::move(root)) {
        (void)file_info(root_.get(), true);
        check_filesystem(root_.get());
        check_directory_permissions(root_.get(), user);
        const auto path = volume_path(root_.get());
        const auto volume_end = path.find(L"}\\");
        if (!path.starts_with(L"\\\\?\\Volume{") || volume_end == std::wstring::npos)
            throw Error("Windows wallet storage requires local NTFS");
        // Rename uses an absolute name. Keep the canonical ancestors open
        // without delete sharing so the name stays bound to this directory.
        for (auto end = path.find(L'\\', volume_end + 2); end != std::wstring::npos;
             end = path.find(L'\\', end + 1)) {
            const auto ancestor = path.substr(0, end);
            Handle pin(CreateFileW(ancestor.c_str(), FILE_READ_ATTRIBUTES, share_without_delete,
                                   nullptr, OPEN_EXISTING, directory_flags, nullptr));
            if (!pin) throw Error("Cannot keep wallet directory ancestors open");
            (void)file_info(pin.get(), true);
            if (volume_path(pin.get()) != ancestor) throw Error("Wallet directory path changed");
            ancestors_.push_back(std::move(pin));
        }
        if (volume_path(root_.get()) != path) throw Error("Wallet directory path changed");
        path_ = path;
    }
    HANDLE get() const { return root_.get(); }
    std::filesystem::path child(const std::filesystem::path& name) const { return path_ / name; }
private:
    Handle root_;
    std::vector<Handle> ancestors_;
    std::filesystem::path path_;
};

struct HeldLock {
    Directory directory;
    Handle file;
};

bool missing(DWORD error) { return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND; }

bool device_name(std::wstring_view name) {
    auto stem = name.substr(0, name.find(L'.'));
    while (!stem.empty() && stem.back() == L' ') stem.remove_suffix(1);
    const auto equal = [](std::wstring_view a, std::wstring_view b) {
        return a.size() == b.size() &&
            CompareStringOrdinal(a.data(), static_cast<int>(a.size()), b.data(),
                                 static_cast<int>(b.size()), TRUE) == CSTR_EQUAL;
    };
    for (const auto reserved : {L"CON", L"PRN", L"AUX", L"NUL", L"CONIN$", L"CONOUT$"})
        if (equal(stem, reserved)) return true;
    return stem.size() == 4 && (equal(stem.substr(0, 3), L"COM") || equal(stem.substr(0, 3), L"LPT")) &&
           std::wstring_view(L"123456789\u00b9\u00b2\u00b3").find(stem.back()) != std::wstring_view::npos;
}

std::filesystem::path wallet_name(const std::filesystem::path& path) {
    auto filename = path.filename();
    const auto& name = filename.native();
    if (name.empty() || name.size() > max_filename_units || name.find_first_of(L"<>:\"|?*") != std::wstring::npos ||
        path.native().find(L'\0') != std::wstring::npos || name.back() == L'.' || name.back() == L' ' ||
        device_name(name))
        throw Error("Invalid wallet filename");
    return filename;
}

Directory open_directory(const std::filesystem::path& path, PSID user) {
    Handle directory(CreateFileW(path.c_str(), GENERIC_WRITE | FILE_READ_ATTRIBUTES | READ_CONTROL,
                                 share_without_delete, nullptr, OPEN_EXISTING, directory_flags, nullptr));
    if (!directory) throw Error("Cannot open wallet directory");
    return Directory(std::move(directory), user);
}

Directory ensure_directory(const std::filesystem::path& path, PSID user) {
    Handle directory(CreateFileW(path.c_str(), GENERIC_WRITE | FILE_READ_ATTRIBUTES | READ_CONTROL,
                                 share_without_delete, nullptr, OPEN_EXISTING, directory_flags, nullptr));
    if (directory) return Directory(std::move(directory), user);
    if (!missing(GetLastError())) throw Error("Cannot open wallet directory");
    const auto parent = path.parent_path().empty() ? std::filesystem::path(L".") : path.parent_path();
    if (parent == path || path.empty()) throw Error("Cannot create wallet directory");
    const auto name = wallet_name(path);
    const auto root = ensure_directory(parent, user);
    OwnerAttributes attributes(user);
    const auto child = root.child(name);
    if (!CreateDirectoryW(child.c_str(), attributes.get()) && GetLastError() != ERROR_ALREADY_EXISTS)
        throw Error("Cannot create wallet directory");
    auto created = open_directory(child, user);
    if (!FlushFileBuffers(root.get())) throw Error("Cannot persist wallet directory creation");
    return created;
}

std::filesystem::path parent_path(const std::filesystem::path& file) {
    return file.parent_path().empty() ? std::filesystem::path(L".") : file.parent_path();
}

DWORD read_bytes(HANDLE file, std::span<Byte> output) {
    DWORD read = 0;
    if (!ReadFile(file, output.data(), static_cast<DWORD>(std::min(output.size(), io_chunk_bytes)), &read, nullptr))
        throw Error("Cannot read wallet file");
    return read;
}

void check_contents(HANDLE file, std::span<const Byte> expected, const char* message) {
    if (!SetFilePointerEx(file, {}, nullptr, FILE_BEGIN)) throw Error(message);
    std::array<Byte, 4096> buffer{};
    while (!expected.empty()) {
        const auto count = read_bytes(file, std::span{buffer}.first(std::min(buffer.size(), expected.size())));
        if (count == 0 || !std::equal(buffer.data(), buffer.data() + count, expected.data()))
            throw Error(message);
        expected = expected.subspan(count);
    }
    if (read_bytes(file, std::span{buffer}.first(1)) != 0) throw Error(message);
}

bool sync_file(HANDLE file, bool directory) {
#ifdef CUPID_WALLET_FILE_TESTING
    if (hooks && hooks->fail_sync && hooks->fail_sync(directory)) return false;
#else
    (void)directory;
#endif
    return FlushFileBuffers(file) != 0;
}

bool delete_on_close(HANDLE file) {
    FILE_DISPOSITION_INFO info{TRUE};
    return SetFileInformationByHandle(file, FileDispositionInfo, &info, sizeof(info)) != 0;
}

void publish(HANDLE file, const std::filesystem::path& target, bool replacing) {
    const auto& name = target.native();
    const auto bytes = name.size() * sizeof(wchar_t);
    constexpr auto offset = offsetof(FILE_RENAME_INFO, FileName);
    const auto size = std::max(sizeof(FILE_RENAME_INFO), offset + bytes + sizeof(wchar_t));
    std::unique_ptr<void, decltype(&std::free)> storage(std::calloc(1, size), std::free);
    if (!storage) throw std::bad_alloc();
    auto* rename = static_cast<FILE_RENAME_INFO*>(storage.get());
    rename->ReplaceIfExists = replacing ? TRUE : FALSE;
    rename->FileNameLength = static_cast<DWORD>(bytes);
    std::memcpy(static_cast<char*>(storage.get()) + offset, name.data(), bytes);
    if (!SetFileInformationByHandle(file, FileRenameInfo, rename, static_cast<DWORD>(size)))
        throw Error(replacing ? "Cannot replace wallet file" :
                                "Cannot publish wallet file; existing files are never overwritten");
}

void write_private_impl(const std::filesystem::path& path, std::span<const Byte> bytes,
                        std::span<const Byte> expected) {
    const auto name = wallet_name(path);
    const User user;
    const auto directory = open_directory(parent_path(path), user.sid());
    std::array<Byte, 16> random{};
    if (RAND_bytes(random.data(), static_cast<int>(random.size())) != 1)
        throw Error("Cannot generate temporary wallet filename");
    const auto temporary = directory.child(".cupid-wallet-" + hex(random));
    OwnerAttributes attributes(user.sid());
    Handle file(CreateFileW(temporary.c_str(), GENERIC_READ | GENERIC_WRITE | DELETE, 0, attributes.get(),
                            CREATE_NEW, FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    if (!file) throw Error("Cannot create temporary wallet file");
    struct Cleanup {
        HANDLE file;
        bool active = true;
        ~Cleanup() { if (active) (void)delete_on_close(file); }
    } cleanup{file.get()};
    check_private_file(file.get(), user.sid());
    WALLET_EVENT(temporary_created);
    auto chunk = io_chunk_bytes;
#ifdef CUPID_WALLET_FILE_TESTING
    if (hooks && hooks->write_limit != 0) chunk = std::min(chunk, hooks->write_limit);
#endif
    auto remaining = bytes;
    while (!remaining.empty()) {
        DWORD written{};
        if (!WriteFile(file.get(), remaining.data(), static_cast<DWORD>(std::min(remaining.size(), chunk)),
                       &written, nullptr) || written == 0)
            throw Error("Cannot finish writing temporary wallet file");
        remaining = remaining.subspan(written);
        WALLET_EVENT(write_progress);
    }
    if (!sync_file(file.get(), false)) throw Error("Cannot flush temporary wallet file");
    WALLET_EVENT(file_synced);
    check_contents(file.get(), bytes, "Cannot verify staged wallet file");
    const auto final = directory.child(name);
    if (!expected.empty()) {
        Handle original(CreateFileW(final.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                    FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
        if (!original) throw Error("Cannot open original wallet file");
        check_private_file(original.get(), user.sid());
        check_contents(original.get(), expected, "Original wallet changed before replacement");
    }
    publish(file.get(), final, !expected.empty());
    cleanup.active = false;
    WALLET_EVENT(published);
    if (!sync_file(directory.get(), true))
        throw Error("Wallet was written, but its directory could not be flushed; preserve the file before retrying");
    WALLET_EVENT(directory_synced);
    file.close_checked("Wallet was written, but its file handle could not be closed; preserve the file");
}
} // namespace

#ifdef CUPID_WALLET_FILE_TESTING
void testing::set_hooks(const Hooks* value) noexcept { hooks = value; }
#endif

Lock::Lock(const std::filesystem::path& path) {
    if (path.native().find(L'\0') != std::wstring::npos) throw Error("Invalid wallet directory");
    const User user;
    auto directory = ensure_directory(path, user.sid());
    const auto name = directory.child(L".wallet.lock");
    OwnerAttributes attributes(user.sid());
    Handle file(CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, share_without_delete, attributes.get(),
                            OPEN_ALWAYS, FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    const bool created = GetLastError() != ERROR_ALREADY_EXISTS;
    if (!file) throw Error("Cannot open wallet lock");
    check_private_file(file.get(), user.sid());
    OVERLAPPED offset{};
    if (!LockFileEx(file.get(), LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &offset))
        throw Error("Wallet directory is already open by another wallet operation");
    if (created && (!FlushFileBuffers(file.get()) || !FlushFileBuffers(directory.get())))
        throw Error("Cannot persist wallet lock");
    handle_ = new HeldLock{std::move(directory), std::move(file)};
}

Lock::~Lock() { delete static_cast<HeldLock*>(handle_); }

std::optional<std::size_t> read_private_if_exists(const std::filesystem::path& path, std::span<Byte> bytes,
                                                 std::size_t limit) {
    if (bytes.size() <= limit) throw Error("Wallet read buffer is too small");
    (void)wallet_name(path);
    Handle file(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                            FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    if (!file) {
        if (missing(GetLastError())) return std::nullopt;
        throw Error("Cannot open wallet file");
    }
    const User user;
    check_private_file(file.get(), user.sid());
    check_filesystem(file.get());
    (void)volume_path(file.get());
    std::size_t size = 0;
    while (size <= limit) {
        const auto count = read_bytes(file.get(), bytes.subspan(size, limit + 1 - size));
        if (count == 0) break;
        size += count;
    }
    if (size == 0 || size > limit) throw Error("Invalid wallet file size");
    return size;
}

std::size_t read_private(const std::filesystem::path& path, std::span<Byte> bytes, std::size_t limit) {
    const auto size = read_private_if_exists(path, bytes, limit);
    if (!size) throw Error("Cannot open wallet file");
    return *size;
}

void write_private(const std::filesystem::path& path, std::span<const Byte> bytes) {
    if (bytes.empty()) throw Error("Cannot publish an empty wallet file");
    write_private_impl(path, bytes, {});
}

void replace_private(const std::filesystem::path& path, std::span<const Byte> expected,
                     std::span<const Byte> bytes) {
    if (expected.empty() || bytes.empty()) throw Error("Cannot replace an empty wallet file");
    write_private_impl(path, bytes, expected);
}

void remove_private(const std::filesystem::path& path, std::span<const Byte> expected) {
    if (expected.empty()) throw Error("Cannot remove an empty wallet record");
    const auto name = wallet_name(path);
    const User user;
    const auto directory = open_directory(parent_path(path), user.sid());
    const auto target = directory.child(name);
    Handle file(CreateFileW(target.c_str(), GENERIC_READ | DELETE, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                            FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    if (file) {
        check_private_file(file.get(), user.sid());
        check_contents(file.get(), expected, "Wallet record changed before removal");
        if (!delete_on_close(file.get())) throw Error("Cannot remove wallet record");
        file.close_checked("Cannot close removed wallet record");
    } else if (!missing(GetLastError())) {
        throw Error("Cannot inspect wallet record");
    }
    if (!sync_file(directory.get(), true)) throw Error("Cannot flush wallet record removal");
}
#undef WALLET_EVENT
} // namespace cupid::wallet_file
