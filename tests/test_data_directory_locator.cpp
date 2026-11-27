#include <filesystem>
#include <fstream>
#include <system_error>
#include <windows.h>

#include <doctest/doctest.h>

#include "app/AppPaths.h"
#include "app/DataRootLocator.h"

namespace {

class ScopedTempDir {
public:
    explicit ScopedTempDir(const std::wstring& leaf)
        : path_(std::filesystem::temp_directory_path() / L"winclipboardx-tests" / leaf) {
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
        std::filesystem::create_directories(path_, ec);
    }

    ~ScopedTempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
    }

    const std::filesystem::path& Path() const noexcept {
        return path_;
    }

private:
    std::filesystem::path path_;
};

}  // namespace

TEST_CASE("data root locator stores bootstrap outside the movable data directory") {
    CHECK(winclipboardx::AppPaths::BootstrapPathForTest(L"C:\\Users\\Tester\\AppData\\Local") ==
          L"C:\\Users\\Tester\\AppData\\Local\\WinClipboardX.bootstrap.json");
}

TEST_CASE("LocalAppData and derived paths never use the working directory") {
    using winclipboardx::AppPaths;
    for (const auto* base : {L"", L".", L"Local", L"C:Local", L"\\Local"}) {
        CHECK(AppPaths::DefaultDataDirectoryForTest(base).empty());
        CHECK(AppPaths::BootstrapPathForTest(base).empty());
        CHECK(AppPaths::SettingsPathForTest(base).empty());
        CHECK(AppPaths::DatabasePathForTest(base).empty());
    }
}

TEST_CASE("data root locator rejects relative paths before reading or writing bootstrap") {
    using winclipboardx::DataRootLocator;
    ScopedTempDir tempDir(L"data-root-locator-relative");
    const auto bootstrap = tempDir.Path() / L"bootstrap.json";
    const auto relative = bootstrap.lexically_relative(std::filesystem::current_path());
    REQUIRE(!relative.empty());
    const auto fallback = (tempDir.Path() / L"default-root").wstring();
    CHECK_FALSE(DataRootLocator::SaveActiveDataDirectory(relative, fallback));
    CHECK_FALSE(DataRootLocator::SaveActiveDataDirectory(bootstrap, L"relative"));
    CHECK_FALSE(std::filesystem::exists(bootstrap));
    CHECK(DataRootLocator::ResolveActiveDataDirectory(relative, fallback).empty());
    CHECK(DataRootLocator::ResolveActiveDataDirectory(bootstrap, L"").empty());
    { std::ofstream out(bootstrap); out << R"({"active_data_root":"relative"})"; REQUIRE(out.good()); }
    CHECK(DataRootLocator::ResolveActiveDataDirectory(bootstrap, fallback).empty());
}

TEST_CASE("data root locator saves and reloads the active data root from bootstrap json") {
    ScopedTempDir tempDir(L"data-root-locator-save-load");
    const auto bootstrapPath = tempDir.Path() / L"WinClipboardX.bootstrap.json";
    const auto fallbackRoot = (tempDir.Path() / L"default-root").wstring();
    const auto configuredRoot = (tempDir.Path() / L"portable-root").wstring();

    REQUIRE(winclipboardx::DataRootLocator::SaveActiveDataDirectory(bootstrapPath, configuredRoot) == true);

    const auto resolved = winclipboardx::DataRootLocator::ResolveActiveDataDirectory(bootstrapPath, fallbackRoot);
    CHECK(std::filesystem::path(resolved) == std::filesystem::path(configuredRoot).lexically_normal());
}

TEST_CASE("data root locator falls back when bootstrap json is missing or invalid") {
    ScopedTempDir tempDir(L"data-root-locator-fallback");
    const auto bootstrapPath = tempDir.Path() / L"WinClipboardX.bootstrap.json";
    const auto fallbackRoot = (tempDir.Path() / L"default-root").wstring();

    CHECK(winclipboardx::DataRootLocator::ResolveActiveDataDirectory(bootstrapPath, fallbackRoot) ==
          std::filesystem::path(fallbackRoot).lexically_normal().wstring());

    {
        std::ofstream stream(bootstrapPath, std::ios::binary | std::ios::trunc);
        stream << "{ this is not valid json ";
    }

    CHECK(winclipboardx::DataRootLocator::ResolveActiveDataDirectory(bootstrapPath, fallbackRoot) ==
          std::filesystem::path(fallbackRoot).lexically_normal().wstring());
}

TEST_CASE("failed bootstrap replacement preserves the previous active directory") {
    ScopedTempDir tempDir(L"data-root-locator-atomic-save");
    const auto bootstrapPath = tempDir.Path() / L"WinClipboardX.bootstrap.json";
    const auto original = (tempDir.Path() / L"original").wstring();
    REQUIRE(winclipboardx::DataRootLocator::SaveActiveDataDirectory(bootstrapPath, original));
    const auto locked = ::CreateFileW(bootstrapPath.c_str(), GENERIC_READ, FILE_SHARE_READ,
                                     nullptr, OPEN_EXISTING, 0, nullptr);
    REQUIRE(locked != INVALID_HANDLE_VALUE);
    const auto saved = winclipboardx::DataRootLocator::SaveActiveDataDirectory(
        bootstrapPath, (tempDir.Path() / L"new").wstring());
    ::CloseHandle(locked);
    CHECK_FALSE(saved);
    CHECK(winclipboardx::DataRootLocator::ResolveActiveDataDirectory(bootstrapPath, (tempDir.Path() / L"fallback").wstring()) == original);
    CHECK(std::distance(std::filesystem::directory_iterator(tempDir.Path()), std::filesystem::directory_iterator()) == 1);
}
