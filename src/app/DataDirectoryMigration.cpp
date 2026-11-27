#include "app/DataDirectoryMigration.h"
#include "ui/UiLanguage.h"

#include <algorithm>
#include <cwctype>
#include <system_error>
#include <vector>

namespace winclipboardx {
namespace {

std::filesystem::path NormalizePath(const std::filesystem::path& path) {
    std::error_code error;
    const auto absolute = std::filesystem::absolute(path, error);
    if (!error) {
        return absolute.lexically_normal();
    }

    return path.lexically_normal();
}

std::wstring Uppercase(std::wstring value) {
    std::transform(
        value.begin(),
        value.end(),
        value.begin(),
        [](const wchar_t ch) { return static_cast<wchar_t>(std::towupper(ch)); });
    return value;
}

std::vector<std::wstring> PathComponents(const std::filesystem::path& path) {
    std::vector<std::wstring> components;
    for (const auto& segment : path) {
        const auto text = segment.wstring();
        if (!text.empty()) {
            components.push_back(Uppercase(text));
        }
    }
    return components;
}

bool IsSamePath(const std::filesystem::path& left, const std::filesystem::path& right) {
    return Uppercase(left.wstring()) == Uppercase(right.wstring());
}

bool IsPathWithin(const std::filesystem::path& root, const std::filesystem::path& candidate) {
    const auto rootParts = PathComponents(root);
    const auto candidateParts = PathComponents(candidate);
    if (rootParts.size() > candidateParts.size()) {
        return false;
    }

    return std::equal(rootParts.begin(), rootParts.end(), candidateParts.begin());
}

bool DirectoryEmpty(const std::filesystem::path& path) {
    std::error_code error;
    return std::filesystem::directory_iterator(path, error) == std::filesystem::directory_iterator();
}

void CopyDirectoryTree(const std::filesystem::path& sourceRoot, const std::filesystem::path& targetRoot) {
    std::filesystem::create_directories(targetRoot);
    for (const auto& entry : std::filesystem::recursive_directory_iterator(sourceRoot)) {
        const auto relativePath = std::filesystem::relative(entry.path(), sourceRoot);
        const auto destinationPath = targetRoot / relativePath;
        if (entry.is_directory()) {
            std::filesystem::create_directories(destinationPath);
            continue;
        }

        if (entry.is_regular_file()) {
            std::filesystem::create_directories(destinationPath.parent_path());
            std::filesystem::copy_file(entry.path(), destinationPath, std::filesystem::copy_options::overwrite_existing);
        }
    }
}

bool VerifyDirectoryTree(const std::filesystem::path& sourceRoot, const std::filesystem::path& targetRoot) {
    for (const auto& entry : std::filesystem::recursive_directory_iterator(sourceRoot)) {
        const auto relativePath = std::filesystem::relative(entry.path(), sourceRoot);
        const auto destinationPath = targetRoot / relativePath;
        if (!std::filesystem::exists(destinationPath)) {
            return false;
        }

        if (entry.is_regular_file()) {
            std::error_code sourceError;
            std::error_code targetError;
            const auto sourceSize = std::filesystem::file_size(entry.path(), sourceError);
            const auto targetSize = std::filesystem::file_size(destinationPath, targetError);
            if (sourceError || targetError || sourceSize != targetSize) {
                return false;
            }
        }
    }

    return true;
}

DataDirectoryMigrationResult Success() {
    return DataDirectoryMigrationResult{true, L""};
}

DataDirectoryMigrationResult Failure(std::wstring message) {
    return DataDirectoryMigrationResult{false, std::move(message)};
}

}  // namespace

DataDirectoryMigrationResult DataDirectoryMigration::ValidateMove(
    const std::filesystem::path& sourceRoot,
    const std::filesystem::path& targetRoot) {
    if (sourceRoot.empty()) {
        return Failure(UiText(L"Current data directory is empty.", L"当前数据目录路径为空。"));
    }
    if (targetRoot.empty()) {
        return Failure(UiText(L"Target data directory is empty.", L"目标数据目录路径为空。"));
    }

    const auto normalizedSource = NormalizePath(sourceRoot);
    const auto normalizedTarget = NormalizePath(targetRoot);
    if (IsSamePath(normalizedSource, normalizedTarget)) {
        return Failure(UiText(L"Target data directory must be different from the current one.", L"目标数据目录必须与当前目录不同。"));
    }
    if (!std::filesystem::exists(normalizedSource) || !std::filesystem::is_directory(normalizedSource)) {
        return Failure(UiText(L"Current data directory does not exist.", L"当前数据目录不存在。"));
    }
    if (IsPathWithin(normalizedSource, normalizedTarget) || IsPathWithin(normalizedTarget, normalizedSource)) {
        return Failure(UiText(L"Target data directory cannot contain the current directory or be contained by it.", L"目标目录与当前目录不能互相包含。"));
    }
    if (std::filesystem::exists(normalizedTarget)) {
        if (!std::filesystem::is_directory(normalizedTarget)) {
            return Failure(UiText(L"Target data directory points to a file.", L"目标数据目录路径指向一个文件。"));
        }
        if (!DirectoryEmpty(normalizedTarget)) {
            return Failure(UiText(L"Target data directory must be empty.", L"目标数据目录必须为空。"));
        }
    }

    return Success();
}

DataDirectoryMigrationResult DataDirectoryMigration::MoveDataRoot(
    const std::filesystem::path& sourceRoot,
    const std::filesystem::path& targetRoot) {
    const auto validation = ValidateMove(sourceRoot, targetRoot);
    if (!validation.success) {
        return validation;
    }

    const auto normalizedSource = NormalizePath(sourceRoot);
    const auto normalizedTarget = NormalizePath(targetRoot);

    try {
        std::filesystem::create_directories(normalizedTarget.parent_path());
        if (std::filesystem::exists(normalizedTarget)) {
            std::filesystem::remove_all(normalizedTarget);
        }

        std::error_code renameError;
        std::filesystem::rename(normalizedSource, normalizedTarget, renameError);
        if (!renameError) {
            return Success();
        }

        CopyDirectoryTree(normalizedSource, normalizedTarget);
        if (!VerifyDirectoryTree(normalizedSource, normalizedTarget)) {
            std::error_code cleanupError;
            std::filesystem::remove_all(normalizedTarget, cleanupError);
            return Failure(UiText(L"Copied data could not be verified at the target directory.", L"无法验证目标目录中的数据副本。"));
        }

        // Keep the complete source until startup has committed to the copy.
        return DataDirectoryMigrationResult{true, L"", true};
    } catch (...) {
        std::error_code cleanupError;
        std::filesystem::remove_all(normalizedTarget, cleanupError);
        return Failure(UiText(L"Failed to move the data directory.", L"无法迁移数据目录。"));
    }
}

DataDirectoryMigrationResult DataDirectoryMigration::CleanupSourceRoot(
    const std::filesystem::path& sourceRoot,
    const std::filesystem::path& targetRoot) {
    const auto normalizedSource = NormalizePath(sourceRoot);
    const auto normalizedTarget = NormalizePath(targetRoot);
    if (sourceRoot.empty() || targetRoot.empty() ||
        IsPathWithin(normalizedSource, normalizedTarget) || IsPathWithin(normalizedTarget, normalizedSource)) {
        return Failure(UiText(L"Cannot clean up overlapping data directories.", L"不能清理存在包含关系的数据目录。"));
    }
    try {
        if (!VerifyDirectoryTree(normalizedSource, normalizedTarget)) {
            return Failure(UiText(L"The copied data directory could not be verified. The original directory was retained.", L"无法验证数据目录副本，已保留原目录。"));
        }
        std::error_code removeError;
        std::filesystem::remove_all(normalizedSource, removeError);
        if (removeError) {
            return DataDirectoryMigrationResult{
                true, UiText(L"The new data directory is active. Some files in the old directory could not be removed:\n", L"新数据目录已启用，但部分旧文件无法删除：\n") +
                    normalizedSource.wstring(), true};
        }
        return Success();
    } catch (...) {
        return DataDirectoryMigrationResult{
            true, UiText(L"The new data directory is active. The old directory needs manual cleanup:\n", L"新数据目录已启用，旧目录需要手动清理：\n") +
                normalizedSource.wstring(), true};
    }
}

}  // namespace winclipboardx
