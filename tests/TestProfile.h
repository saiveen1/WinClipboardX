#pragma once

#include "app/AppPaths.h"

#include <windows.h>
#include <objbase.h>
#include <sddl.h>
#include <winternl.h>

#include <cstdio>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>

namespace winclipboardx::test {

// Single-threaded setup before doctest; all fixture workers must finish before teardown.
class TestProfile {
    using Path = std::filesystem::path;
    struct Close { void operator()(HANDLE h) const noexcept { ::CloseHandle(h); } };
    using Handle = std::unique_ptr<void, Close>;
    Path previousCwd_ = std::filesystem::current_path();
    Handle captureDirectory_;

    static void check(bool ok, const char* reason) {
        if (!ok) throw std::runtime_error(reason);
    }

    static Handle directory(Path path, DWORD sharing) {
        check(path.is_absolute(), "profile boundary must be absolute");
        while (path != path.root_path() && !path.has_filename()) path = path.parent_path();
        const auto h = ::CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES, sharing, nullptr,
            OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
        check(h != INVALID_HANDLE_VALUE, "cannot identify profile boundary directory");
        Handle result(h);
        BY_HANDLE_FILE_INFORMATION info{};
        check(::GetFileInformationByHandle(h, &info) && (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY),
            "profile boundary must be a directory");
        return result;
    }

    static std::wstring finalName(HANDLE h, DWORD volume) {
        const auto n = ::GetFinalPathNameByHandleW(h, nullptr, 0, volume);
        check(n != 0, "cannot resolve profile boundary");
        std::wstring result(n, L'\0');
        const auto used = ::GetFinalPathNameByHandleW(h, result.data(), n, volume);
        check(used && used < n, "unstable profile boundary");
        result.resize(used);
        return result;
    }

    static bool contains(std::wstring parent, const std::wstring& path) {
        while (!parent.empty() && parent.back() == L'\\') parent.pop_back();
        const auto n = static_cast<int>(parent.size());
        return path.size() >= parent.size() &&
            ::CompareStringOrdinal(parent.data(), n, path.data(), n, TRUE) == CSTR_EQUAL &&
            (path.size() == parent.size() || path[parent.size()] == L'\\');
    }

    // Win32 CreateDirectory returns no handle. FILE_CREATE acquires the directory and
    // its identity in one operation; FILE_OPEN below never follows a child reparse point.
    static Handle child(HANDLE parent, const wchar_t* name, USHORT bytes,
                        PSECURITY_DESCRIPTOR createWith = nullptr) {
        using Create = NTSTATUS (NTAPI*)(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES, PIO_STATUS_BLOCK,
            PLARGE_INTEGER, ULONG, ULONG, ULONG, ULONG, PVOID, ULONG);
        static const auto create = reinterpret_cast<Create>(
            ::GetProcAddress(::GetModuleHandleW(L"ntdll.dll"), "NtCreateFile"));
        check(create != nullptr, "profile directory API unavailable");
        UNICODE_STRING leaf{bytes, bytes, const_cast<PWSTR>(name)};
        OBJECT_ATTRIBUTES attributes{};
        attributes.Length = sizeof(attributes);
        attributes.RootDirectory = parent;
        attributes.ObjectName = &leaf;
        attributes.SecurityDescriptor = createWith;
        IO_STATUS_BLOCK status{};
        HANDLE h = nullptr;
        const auto result = create(&h, FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES | DELETE | SYNCHRONIZE,
            &attributes, &status, nullptr, FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ,
            createWith ? FILE_CREATE : FILE_OPEN,
            FILE_OPEN_REPARSE_POINT | FILE_SYNCHRONOUS_IO_NONALERT | (createWith ? FILE_DIRECTORY_FILE : 0),
            nullptr, 0);
        check(result >= 0, createWith ? "cannot exclusively create profile" : "cannot safely open fixture entry");
        return Handle(h);
    }

    // Enumeration and deletion are handle-relative throughout; no pathname can redirect cleanup.
    static void removeOwned(HANDLE h) {
        BY_HANDLE_FILE_INFORMATION info{};
        check(::GetFileInformationByHandle(h, &info), "cannot inspect owned fixture entry");
        if ((info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && !(info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
            alignas(FILE_ID_BOTH_DIR_INFO) unsigned char buffer[4096];
            auto query = FileIdBothDirectoryRestartInfo;
            while (::GetFileInformationByHandleEx(h, query, buffer, sizeof(buffer))) {
                for (auto p = buffer;;) {
                    const auto& entry = *reinterpret_cast<const FILE_ID_BOTH_DIR_INFO*>(p);
                    const auto n = entry.FileNameLength / sizeof(wchar_t);
                    if (!(n == 1 && entry.FileName[0] == L'.') &&
                        !(n == 2 && entry.FileName[0] == L'.' && entry.FileName[1] == L'.')) {
                        auto item = child(h, entry.FileName, static_cast<USHORT>(entry.FileNameLength));
                        removeOwned(item.get());
                    }
                    if (!entry.NextEntryOffset) break;
                    p += entry.NextEntryOffset;
                }
                query = FileIdBothDirectoryInfo;
            }
            const auto error = ::GetLastError();
            check(error == ERROR_NO_MORE_FILES || error == ERROR_FILE_NOT_FOUND, "cannot enumerate owned fixture directory");
        }
        FILE_DISPOSITION_INFO disposition{TRUE};
        check(::SetFileInformationByHandle(h, FileDispositionInfo, &disposition, sizeof(disposition)),
            "cannot remove owned fixture entry");
    }

    struct OwnedRoot {
        Handle handle;
        ~OwnedRoot() noexcept {
            if (!handle) return;
            try { removeOwned(handle.get()); }
            catch (const std::exception& e) { std::fprintf(stderr, "TestProfile cleanup: %s\n", e.what()); std::terminate(); }
        }
    } root_;

    struct Variable {
        const wchar_t* name;
        std::optional<std::wstring> native;
        std::wstring crt;
        bool changed = false;

        void redirect(const Path& path) {
            ::SetLastError(ERROR_SUCCESS);
            const auto size = ::GetEnvironmentVariableW(name, nullptr, 0);
            if (size) {
                native.emplace(size, L'\0');
                ::SetLastError(ERROR_SUCCESS);
                const auto used = ::GetEnvironmentVariableW(name, native->data(), size);
                check(used < size && (used || ::GetLastError() == ERROR_SUCCESS), "cannot snapshot process environment");
                native->resize(used);
            } else {
                check(::GetLastError() == ERROR_ENVVAR_NOT_FOUND, "cannot snapshot process environment");
            }
            if (const auto* value = ::_wgetenv(name)) crt = value;
            changed = true;
            check(::_wputenv_s(name, path.c_str()) == 0 && ::SetEnvironmentVariableW(name, path.c_str()),
                "cannot isolate process environment");
        }

        ~Variable() noexcept {
            if (!changed) return;
            const bool crtOk = ::_wputenv_s(name, crt.c_str()) == 0;
            const bool nativeOk = ::SetEnvironmentVariableW(name, native ? native->c_str() : nullptr) ||
                (!native && ::GetLastError() == ERROR_ENVVAR_NOT_FOUND);
            if (!crtOk || !nativeOk) std::terminate();
        }
    } variables_[8]{{L"LOCALAPPDATA"}, {L"APPDATA"}, {L"USERPROFILE"}, {L"HOME"},
                    {L"TEMP"}, {L"TMP"}, {L"TMPDIR"}, {L"TEMPDIR"}};

public:
    // Standard runs keep even an interrupted fixture in the disposable build tree.
    static Path buildFixtureParent() {
        std::wstring exe(32768, L'\0');
        const DWORD n = ::GetModuleFileNameW(nullptr, exe.data(), static_cast<DWORD>(exe.size()));
        check(n && n < exe.size(), "cannot locate test executable");
        exe.resize(n);
        const Path build = Path(exe).parent_path();
        check(build.is_absolute() && std::filesystem::is_regular_file(build / L"CTestTestfile.cmake"),
            "run the test executable from its CMake build directory");
        return build;
    }

    explicit TestProfile(const Path& configuredDirectory) {
        auto parent = directory(buildFixtureParent(), FILE_SHARE_READ | FILE_SHARE_WRITE);
        if (const auto* capture = ::_wgetenv(L"WINCLIPBOARDX_UI_CAPTURE_DIR"); capture && *capture) {
            check(Path(capture).is_absolute(), "UI capture directory must be absolute");
            captureDirectory_ = directory(capture, FILE_SHARE_READ | FILE_SHARE_WRITE);
        }
        if (std::filesystem::exists(configuredDirectory)) {
            const auto data = directory(configuredDirectory, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE);
            const auto a = finalName(data.get(), VOLUME_NAME_GUID), b = finalName(parent.get(), VOLUME_NAME_GUID);
            check(!contains(a, b) && !contains(b, a), "fixture workspace overlaps the configured data directory");
            if (captureDirectory_) check(!contains(a, finalName(captureDirectory_.get(), VOLUME_NAME_GUID)),
                "UI captures must be outside the data directory");
        }
        DWORD flags = 0;
        check(::GetVolumeInformationByHandleW(parent.get(), nullptr, 0, nullptr, nullptr, &flags, nullptr, 0) &&
            (flags & FILE_PERSISTENT_ACLS), "fixture workspace cannot enforce a private profile ACL");
        GUID id{};
        wchar_t leaf[39]{};
        check(SUCCEEDED(::CoCreateGuid(&id)) && ::StringFromGUID2(id, leaf, 39) == 39, "cannot name profile");
        PSECURITY_DESCRIPTOR acl = nullptr;
        check(::ConvertStringSecurityDescriptorToSecurityDescriptorW(
            L"D:P(A;OICI;FA;;;OW)(A;OICI;FA;;;SY)", SDDL_REVISION_1, &acl, nullptr), "cannot secure profile");
        struct FreeAcl { void operator()(void* p) const noexcept { ::LocalFree(static_cast<HLOCAL>(p)); } };
        std::unique_ptr<void, FreeAcl> freeAcl(acl);
        root_.handle = child(parent.get(), leaf, sizeof(leaf) - sizeof(wchar_t), acl);
        auto resolved = finalName(root_.handle.get(), VOLUME_NAME_DOS);
        check(resolved.size() > 6 && resolved.compare(0, 4, L"\\\\?\\") == 0 && resolved[5] == L':',
            "profile needs a local drive path");
        const Path root(resolved.substr(4)), local = root / L"Local", temp = root / L"Temp";
        check(::CreateDirectoryW(local.c_str(), nullptr) && ::CreateDirectoryW(temp.c_str(), nullptr),
            "cannot exclusively create fixture subdirectories");
        for (auto& variable : variables_) {
            const std::wstring key(variable.name);
            variable.redirect((key == L"LOCALAPPDATA" || key == L"APPDATA") ? local :
                (key == L"HOME" || key == L"USERPROFILE") ? root : temp);
        }
        check(std::filesystem::equivalent(std::filesystem::temp_directory_path(), temp),
            "CRT temporary path escaped fixture profile");
        auto fixtureLocal = std::make_shared<const std::wstring>(local.native());
        std::filesystem::current_path(temp);
        AppPaths::SetLocalAppDataForTest(std::move(fixtureLocal));
    }

    ~TestProfile() noexcept {
        AppPaths::SetLocalAppDataForTest(nullptr);
        if (!::SetCurrentDirectoryW(previousCwd_.c_str())) std::terminate();
    }
    TestProfile(const TestProfile&) = delete;
    TestProfile& operator=(const TestProfile&) = delete;
};

}  // namespace winclipboardx::test
