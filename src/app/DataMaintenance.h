#pragma once

#include <string>

namespace winclipboardx {

enum class HistoryClearScope {
    None,
    All,
    TextOnly,
    ImagesOnly,
};

struct DatabaseExportResult {
    bool success = false;
    std::wstring exportedPath;
    std::wstring message;
};

struct HistoryClearResult {
    bool success = false;
    int deletedRows = 0;
    std::wstring message;
};

struct ImageCleanupResult {
    bool success = false;
    int deletedHistoryRows = 0;
    int deletedFavoriteRows = 0;
    int removedOriginalFiles = 0;
    int removedThumbnailFiles = 0;
    std::wstring message;
};

struct TextDeduplicationResult {
    int removedRows = 0;
    int mergedGroups = 0;
    int relinkedFavorites = 0;
};

}  // namespace winclipboardx
