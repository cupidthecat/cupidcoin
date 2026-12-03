// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <sddl.h>
#include "cupid/types.hpp"
#include <filesystem>
#include <memory>

namespace cupid::test_data {
inline void create_windows_wallet_fixture_directory(const std::filesystem::path& path) {
    HANDLE handle = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &handle))
        throw Error("Cannot open wallet fixture token");
    const std::unique_ptr<void, decltype(&CloseHandle)> token(handle, CloseHandle);
    DWORD size = 0;
    (void)GetTokenInformation(token.get(), TokenUser, nullptr, 0, &size);
    Bytes information(size);
    if (size == 0 || !GetTokenInformation(token.get(), TokenUser, information.data(), size, &size))
        throw Error("Cannot read wallet fixture token");
    LPWSTR text = nullptr;
    if (!ConvertSidToStringSidW(reinterpret_cast<const TOKEN_USER*>(information.data())->User.Sid, &text))
        throw Error("Cannot identify wallet fixture user");
    const std::unique_ptr<wchar_t, decltype(&LocalFree)> sid(text, LocalFree);
    const std::wstring sddl = std::wstring(L"O:") + sid.get() + L"D:P(A;OICI;FA;;;" + sid.get() + L")";
    PSECURITY_DESCRIPTOR raw = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &raw, nullptr))
        throw Error("Cannot create wallet fixture security descriptor");
    const std::unique_ptr<void, decltype(&LocalFree)> security(raw, LocalFree);
    SECURITY_ATTRIBUTES attributes{sizeof(SECURITY_ATTRIBUTES), security.get(), FALSE};
    if (!CreateDirectoryW(path.c_str(), &attributes)) throw Error("Cannot create private wallet fixture directory");
}

inline DWORD run_windows_wallet_fixture_child(const std::filesystem::path& executable, std::wstring command) {
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    command = L"\"" + executable.native() + L"\" " + command;
    if (!CreateProcessW(executable.c_str(), command.data(), nullptr, nullptr, FALSE, 0,
                        nullptr, nullptr, &startup, &process))
        throw Error("Cannot start wallet test child");
    const std::unique_ptr<void, decltype(&CloseHandle)> child(process.hProcess, CloseHandle);
    (void)CloseHandle(process.hThread);
    if (WaitForSingleObject(child.get(), 15000) != WAIT_OBJECT_0) {
        (void)TerminateProcess(child.get(), 98);
        (void)WaitForSingleObject(child.get(), 5000);
        throw Error("Wallet test child did not exit");
    }
    DWORD status{};
    if (!GetExitCodeProcess(child.get(), &status)) throw Error("Cannot get wallet test child exit status");
    return status;
}
} // namespace cupid::test_data
