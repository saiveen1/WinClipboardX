#pragma once

#include <filesystem>
#include <string>

namespace winclipboardx {

struct DataDirectoryMigrationResult {
    bool success = false;
    std::wstring message;
    bool sourceCleanupPending = false;
};

class DataDirectoryMigration {
public:
    static DataDirectoryMigrationResult ValidateMove(
        const std::filesystem::path& sourceRoot,
        const std::filesystem::path& targetRoot);
    static DataDirectoryMigrationResult MoveDataRoot(
        const std::filesystem::path& sourceRoot,
        const std::filesystem::path& targetRoot);
    // Only call after the startup location has been saved to targetRoot.
    static DataDirectoryMigrationResult CleanupSourceRoot(
        const std::filesystem::path& sourceRoot,
        const std::filesystem::path& targetRoot);
};

}  // namespace winclipboardx
