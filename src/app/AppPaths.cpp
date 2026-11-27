#include "app/AppPaths.h"

#include <ShlObj.h>

#include <cstdlib>
#include <filesystem>
#include <memory>
#include <utility>

namespace winclipboardx {
namespace {

std::wstring JoinPath(const std::wstring& baseDir, const std::wstring& child) {
    const std::filesystem::path base(baseDir);
    return base.is_absolute() ? (base / child).wstring() : std::wstring{};
}

std::shared_ptr<const std::wstring>& FixtureLocalAppData() {
    static std::shared_ptr<const std::wstring> directory;
    return directory;
}

std::wstring ReadLocalAppData() {
    if (const auto directory = std::atomic_load(&FixtureLocalAppData())) return *directory;
    PWSTR localAppData = nullptr;
    const auto result = SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_DEFAULT, nullptr, &localAppData);
    std::wstring path(SUCCEEDED(result) && localAppData ? localAppData : L"");
    CoTaskMemFree(localAppData);
    wchar_t* envValue = nullptr;
    std::size_t envLen = 0;
    if (FAILED(result) && _wdupenv_s(&envValue, &envLen, L"LOCALAPPDATA") == 0 && envValue) {
        path = envValue;
        std::free(envValue);
    }
    std::error_code error;
    const std::filesystem::path base(path);
    return base.is_absolute() && std::filesystem::is_directory(base, error) ? path : std::wstring{};
}

}  // namespace

void AppPaths::SetLocalAppDataForTest(std::shared_ptr<const std::wstring> directory) noexcept {
    std::atomic_store(&FixtureLocalAppData(), std::move(directory));
}

std::wstring AppPaths::DefaultDataDirectoryForTest(const std::wstring& localAppData) {
    return JoinPath(localAppData, L"WinClipboardX");
}

std::wstring AppPaths::DatabasePathForTest(const std::wstring& baseDir) {
    return JoinPath(baseDir, L"WinClipboardX.db");
}

std::wstring AppPaths::SettingsPathForTest(const std::wstring& baseDir) {
    return JoinPath(baseDir, L"settings.json");
}

std::wstring AppPaths::BootstrapPathForTest(const std::wstring& localAppData) {
    return JoinPath(localAppData, L"WinClipboardX.bootstrap.json");
}

std::wstring AppPaths::DefaultDataDirectory() {
    return DefaultDataDirectoryForTest(ReadLocalAppData());
}

std::wstring AppPaths::DatabasePath() {
    return DatabasePathForTest(DefaultDataDirectory());
}

std::wstring AppPaths::SettingsPath() {
    return SettingsPathForTest(DefaultDataDirectory());
}

std::wstring AppPaths::BootstrapPath() {
    return BootstrapPathForTest(ReadLocalAppData());
}

}  // namespace winclipboardx
