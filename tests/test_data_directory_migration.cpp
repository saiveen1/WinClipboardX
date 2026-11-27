#include <filesystem>
#include <fstream>
#include <system_error>
#include <windows.h>

#include <doctest/doctest.h>

#include "app/DataDirectoryMigration.h"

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

void WriteFileText(const std::filesystem::path& path, const std::string& value) {
    std::filesystem::create_directories(path.parent_path());
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    stream << value;
}

std::string ReadFileText(const std::filesystem::path& path) {
    std::ifstream stream(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
}

}  // namespace

TEST_CASE("data directory migration moves the full directory tree and removes the source root") {
    ScopedTempDir tempDir(L"data-directory-migration-move");
    const auto sourceRoot = tempDir.Path() / L"source-root";
    const auto targetRoot = tempDir.Path() / L"target-root";

    WriteFileText(sourceRoot / L"settings.json", "{\"toggle_hotkey\":\"Win+V\"}");
    WriteFileText(sourceRoot / L"WinClipboardX.db", "db");
    WriteFileText(sourceRoot / L"WinClipboardX.db-wal", "wal");
    WriteFileText(sourceRoot / L"images" / L"thumbs" / L"a.png", "png");
    WriteFileText(sourceRoot / L"imports" / L"quickclipboard" / L"import-state.json", "{\"done\":true}");

    const auto result = winclipboardx::DataDirectoryMigration::MoveDataRoot(sourceRoot, targetRoot);
    CHECK(result.success == true);
    CHECK(result.message.empty());
    CHECK_FALSE(std::filesystem::exists(sourceRoot));
    CHECK(ReadFileText(targetRoot / L"settings.json") == "{\"toggle_hotkey\":\"Win+V\"}");
    CHECK(ReadFileText(targetRoot / L"WinClipboardX.db") == "db");
    CHECK(ReadFileText(targetRoot / L"WinClipboardX.db-wal") == "wal");
    CHECK(ReadFileText(targetRoot / L"images" / L"thumbs" / L"a.png") == "png");
    CHECK(ReadFileText(targetRoot / L"imports" / L"quickclipboard" / L"import-state.json") == "{\"done\":true}");
}

TEST_CASE("data directory migration rejects a non-empty target directory") {
    ScopedTempDir tempDir(L"data-directory-migration-non-empty-target");
    const auto sourceRoot = tempDir.Path() / L"source-root";
    const auto targetRoot = tempDir.Path() / L"target-root";

    WriteFileText(sourceRoot / L"settings.json", "{}");
    WriteFileText(targetRoot / L"existing.txt", "occupied");

    const auto result = winclipboardx::DataDirectoryMigration::MoveDataRoot(sourceRoot, targetRoot);
    CHECK(result.success == false);
    CHECK(result.message.empty() == false);
    CHECK(std::filesystem::exists(sourceRoot));
    CHECK(ReadFileText(targetRoot / L"existing.txt") == "occupied");
}

TEST_CASE("copied data roots remain complete until activation and survive source cleanup failure") {
    ScopedTempDir tempDir(L"data-directory-migration-copy-cleanup");
    const auto sourceRoot = tempDir.Path() / L"source-root";
    const auto targetRoot = tempDir.Path() / L"target-root";
    WriteFileText(sourceRoot / L"settings.json", "settings");
    WriteFileText(sourceRoot / L"WinClipboardX.db", "database");
    WriteFileText(sourceRoot / L"locked.png", "image");
    struct Handle {
        HANDLE value;
        ~Handle() { if (value != INVALID_HANDLE_VALUE) ::CloseHandle(value); }
    };
    Handle directoryHandle{::CreateFileW(sourceRoot.c_str(), GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr)};
    REQUIRE(directoryHandle.value != INVALID_HANDLE_VALUE);
    Handle imageHandle{::CreateFileW((sourceRoot / L"locked.png").c_str(), GENERIC_READ,
        FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr)};
    REQUIRE(imageHandle.value != INVALID_HANDLE_VALUE);

    const auto result = winclipboardx::DataDirectoryMigration::MoveDataRoot(sourceRoot, targetRoot);
    REQUIRE(result.success);
    REQUIRE(result.sourceCleanupPending);
    CHECK(ReadFileText(sourceRoot / L"settings.json") == "settings");
    CHECK(ReadFileText(sourceRoot / L"WinClipboardX.db") == "database");
    CHECK(ReadFileText(sourceRoot / L"locked.png") == "image");

    const auto cleanup = winclipboardx::DataDirectoryMigration::CleanupSourceRoot(sourceRoot, targetRoot);
    CHECK(cleanup.success);
    CHECK(cleanup.sourceCleanupPending);
    CHECK_FALSE(cleanup.message.empty());
    CHECK(ReadFileText(targetRoot / L"settings.json") == "settings");
    CHECK(ReadFileText(targetRoot / L"WinClipboardX.db") == "database");
    CHECK(ReadFileText(targetRoot / L"locked.png") == "image");
}
