#include "storage/DataMaintenance.h"

#include "core/Models.h"
#include "ui/UiLanguage.h"

#include <chrono>
#include <filesystem>
#include <set>
#include <system_error>
#include <utility>
#include <vector>
#include <cwctype>
#include <stdexcept>

namespace winclipboardx {
namespace {

std::wstring NormalizeStoredPath(const std::wstring& value) {
    if (value.empty()) {
        return L"";
    }

    return std::filesystem::path(value).lexically_normal().wstring();
}

std::filesystem::path ResolveDataPath(const std::wstring& storeRoot, const std::wstring& storedPath) {
    if (storedPath.empty()) {
        return {};
    }

    std::filesystem::path path(storedPath);
    if (path.is_absolute() || storeRoot.empty()) {
        return path.lexically_normal();
    }

    return (std::filesystem::path(storeRoot) / path).lexically_normal();
}

std::wstring ImagePathKey(const std::filesystem::path& path) {
    auto key = std::filesystem::absolute(path).lexically_normal().wstring();
    for (auto& character : key) character = static_cast<wchar_t>(std::towlower(character));
    return key;
}

void CheckCanceled(const Database& db) {
    if (db.IsCancellationRequested()) throw std::runtime_error("Operation canceled");
}

bool FileExists(const std::filesystem::path& path) {
    if (path.empty()) {
        return false;
    }

    std::error_code error;
    const auto exists = std::filesystem::exists(path, error);
    if (error) throw std::system_error(error, "Unable to inspect image file");
    return exists;
}

std::wstring ClearScopeLabel(const HistoryClearScope scope) {
    switch (scope) {
        case HistoryClearScope::All:
            return UiText(L"all history", L"全部历史记录");
        case HistoryClearScope::TextOnly:
            return UiText(L"text history", L"文本历史记录");
        case HistoryClearScope::ImagesOnly:
            return UiText(L"image history", L"图片历史记录");
        case HistoryClearScope::None:
        default:
            return UiText(L"history", L"历史记录");
    }
}

std::wstring HistoryFilterClause(const HistoryClearScope scope) {
    switch (scope) {
        case HistoryClearScope::TextOnly:
            return L" WHERE item_kind = 'text'";
        case HistoryClearScope::ImagesOnly:
            return L" WHERE item_kind = 'image'";
        case HistoryClearScope::All:
        case HistoryClearScope::None:
        default:
            return L"";
    }
}

struct ReferencedImagePaths {
    std::set<std::wstring> originals;
    std::set<std::wstring> thumbnails;
};

ReferencedImagePaths CollectReferencedImagePaths(Database& db, const std::wstring& storeRoot) {
    ReferencedImagePaths paths;

    auto history = db.Prepare(
        L"SELECT COALESCE(image_rel_path, ''), COALESCE(thumb_rel_path, '') "
        L"FROM history_items WHERE item_kind = 'image'");
    while (history.Step()) {
        CheckCanceled(db);
        const auto imageRelPath = NormalizeStoredPath(history.ColumnText(0));
        const auto thumbRelPath = NormalizeStoredPath(history.ColumnText(1));
        if (!imageRelPath.empty()) {
            paths.originals.insert(ImagePathKey(ResolveDataPath(storeRoot, imageRelPath)));
        }
        if (!thumbRelPath.empty()) {
            paths.thumbnails.insert(ImagePathKey(ResolveDataPath(storeRoot, thumbRelPath)));
        }
    }

    auto favorites = db.Prepare(
        L"SELECT COALESCE(image_rel_path, ''), COALESCE(thumb_rel_path, '') "
        L"FROM favorites WHERE item_kind = 'image'");
    while (favorites.Step()) {
        CheckCanceled(db);
        const auto imageRelPath = NormalizeStoredPath(favorites.ColumnText(0));
        const auto thumbRelPath = NormalizeStoredPath(favorites.ColumnText(1));
        if (!imageRelPath.empty()) {
            paths.originals.insert(ImagePathKey(ResolveDataPath(storeRoot, imageRelPath)));
        }
        if (!thumbRelPath.empty()) {
            paths.thumbnails.insert(ImagePathKey(ResolveDataPath(storeRoot, thumbRelPath)));
        }
    }

    return paths;
}

std::vector<long long> CollectMissingHistoryImageIds(Database& db, const std::wstring& storeRoot) {
    std::vector<long long> ids;
    auto statement = db.Prepare(
        L"SELECT id, COALESCE(image_rel_path, '') "
        L"FROM history_items WHERE item_kind = 'image'");
    while (statement.Step()) {
        CheckCanceled(db);
        if (!FileExists(ResolveDataPath(storeRoot, statement.ColumnText(1)))) {
            ids.push_back(statement.ColumnInt64(0));
        }
    }
    return ids;
}

std::vector<std::wstring> CollectMissingFavoriteImageIds(Database& db, const std::wstring& storeRoot) {
    std::vector<std::wstring> ids;
    auto statement = db.Prepare(
        L"SELECT id, COALESCE(image_rel_path, '') "
        L"FROM favorites WHERE item_kind = 'image'");
    while (statement.Step()) {
        CheckCanceled(db);
        if (!FileExists(ResolveDataPath(storeRoot, statement.ColumnText(1)))) {
            ids.push_back(statement.ColumnText(0));
        }
    }
    return ids;
}

int RemoveUnreferencedFiles(
    const Database& db,
    const std::filesystem::path& storeRoot,
    const std::filesystem::path& baseDirectory,
    const std::set<std::wstring>& referencedPaths) {
    std::error_code error;
    if (storeRoot.empty() || !std::filesystem::exists(baseDirectory, error) || error) {
        return 0;
    }

    int removedCount = 0;
    for (std::filesystem::recursive_directory_iterator it(baseDirectory, error), end; it != end && !error; it.increment(error)) {
        CheckCanceled(db);
        if (error || !it->is_regular_file()) {
            continue;
        }

        const auto relative = std::filesystem::relative(it->path(), storeRoot, error);
        if (error) {
            error.clear();
            continue;
        }

        if (referencedPaths.find(ImagePathKey(it->path())) != referencedPaths.end()) {
            continue;
        }

        std::filesystem::remove(it->path(), error);
        if (!error) {
            ++removedCount;
        } else {
            error.clear();
        }
    }

    return removedCount;
}

}  // namespace

DataMaintenanceService::DataMaintenanceService(Database& db, std::wstring storeRoot)
    : db_(db),
      storeRoot_(std::move(storeRoot)) {}

DatabaseExportResult DataMaintenanceService::ExportDatabase(const std::wstring& destinationDirectory) const {
    DatabaseExportResult result;
    const auto trimmedTarget = NormalizeStoredPath(destinationDirectory);
    if (trimmedTarget.empty()) {
        result.message = UiText(L"Choose an export directory before exporting the database.", L"请先选择导出目录，再导出数据库。");
        return result;
    }

    try {
        const auto exportFileName = L"winclipboardx-export-"
            + std::to_wstring(
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::system_clock::now().time_since_epoch())
                    .count())
            + L".db";
        const auto exportPath = (std::filesystem::path(trimmedTarget) / exportFileName).wstring();
        db_.BackupToFile(exportPath);
        result.success = true;
        result.exportedPath = exportPath;
        result.message = UiText(L"Database exported to:\n", L"数据库已导出至：\n") + exportPath;
    } catch (const std::exception& error) {
        result.message = UiText(L"Database export failed: ", L"数据库导出失败：")
            + std::wstring(error.what(), error.what() + std::char_traits<char>::length(error.what()));
    }

    return result;
}

HistoryClearResult DataMaintenanceService::ClearHistory(const HistoryClearScope scope) const {
    HistoryClearResult result;
    if (scope == HistoryClearScope::None) {
        result.success = true;
        result.message = UiText(L"No history cleanup was requested.", L"未选择清理历史记录。");
        return result;
    }

    try {
        const auto whereClause = HistoryFilterClause(scope);
        auto countStatement = db_.Prepare(L"SELECT COUNT(*) FROM history_items" + whereClause);
        if (countStatement.Step()) {
            result.deletedRows = countStatement.ColumnInt(0);
        }

        db_.Execute("BEGIN IMMEDIATE");
        try {
            auto deleteStatement = db_.Prepare(L"DELETE FROM history_items" + whereClause);
            deleteStatement.Execute();
            db_.Execute("COMMIT");
        } catch (...) {
            db_.Execute("ROLLBACK");
            throw;
        }

        result.success = true;
        result.message = UiText(L"Cleared ", L"已清理") + ClearScopeLabel(scope)
            + UiText(L": ", L"：") + std::to_wstring(result.deletedRows) + UiText(L" row(s).", L" 条。");
    } catch (const std::exception& error) {
        result.message = UiText(L"History cleanup failed: ", L"历史记录清理失败：")
            + std::wstring(error.what(), error.what() + std::char_traits<char>::length(error.what()));
    }

    return result;
}

ImageCleanupResult DataMaintenanceService::CleanupImageArtifacts() const {
    ImageCleanupResult result;

    try {
        CheckCanceled(db_);
        const auto missingHistoryIds = CollectMissingHistoryImageIds(db_, storeRoot_);
        const auto missingFavoriteIds = CollectMissingFavoriteImageIds(db_, storeRoot_);

        if (!missingHistoryIds.empty() || !missingFavoriteIds.empty()) {
            db_.Execute("BEGIN IMMEDIATE");
            try {
                auto deleteHistory = db_.Prepare(L"DELETE FROM history_items WHERE id = ?");
                for (const auto historyId : missingHistoryIds) {
                    deleteHistory.Bind(1, historyId);
                    deleteHistory.Execute();
                    deleteHistory = db_.Prepare(L"DELETE FROM history_items WHERE id = ?");
                }

                auto deleteFavorite = db_.Prepare(L"DELETE FROM favorites WHERE id = ?");
                for (const auto& favoriteId : missingFavoriteIds) {
                    deleteFavorite.Bind(1, favoriteId);
                    deleteFavorite.Execute();
                    deleteFavorite = db_.Prepare(L"DELETE FROM favorites WHERE id = ?");
                }

                db_.Execute("COMMIT");
            } catch (...) {
                db_.Execute("ROLLBACK");
                throw;
            }
        }

        auto referencedPaths = CollectReferencedImagePaths(db_, storeRoot_);
        // Older rows can use the original file as their thumbnail (and vice versa).
        // A reference in either column must protect a file from garbage collection.
        referencedPaths.originals.insert(referencedPaths.thumbnails.begin(), referencedPaths.thumbnails.end());
        referencedPaths.thumbnails = referencedPaths.originals;
        const auto storeRoot = std::filesystem::path(storeRoot_);
        result.removedOriginalFiles = RemoveUnreferencedFiles(
            db_,
            storeRoot,
            storeRoot / "images" / "original",
            referencedPaths.originals);
        result.removedOriginalFiles += RemoveUnreferencedFiles(
            db_,
            storeRoot,
            storeRoot / "imports" / "quickclipboard" / "assets",
            referencedPaths.originals);
        result.removedThumbnailFiles = RemoveUnreferencedFiles(
            db_,
            storeRoot,
            storeRoot / "images" / "thumbs",
            referencedPaths.thumbnails);
        result.deletedHistoryRows = static_cast<int>(missingHistoryIds.size());
        result.deletedFavoriteRows = static_cast<int>(missingFavoriteIds.size());
        result.success = true;
        result.message =
            UiText(L"Removed invalid image references and orphaned cache files.\nHistory rows: ",
                   L"已移除无效图片引用和无引用的缓存文件。\n历史记录：") + std::to_wstring(result.deletedHistoryRows)
            + UiText(L"\nFavorite rows: ", L"\n收藏记录：") + std::to_wstring(result.deletedFavoriteRows)
            + UiText(L"\nOriginal files: ", L"\n原图文件：") + std::to_wstring(result.removedOriginalFiles)
            + UiText(L"\nThumbnail files: ", L"\n缩略图文件：") + std::to_wstring(result.removedThumbnailFiles);
    } catch (const std::exception& error) {
        result.message = UiText(L"Image cleanup failed: ", L"图片清理失败：")
            + std::wstring(error.what(), error.what() + std::char_traits<char>::length(error.what()));
    }

    return result;
}

}  // namespace winclipboardx
