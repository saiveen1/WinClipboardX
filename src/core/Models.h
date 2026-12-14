#pragma once

#include <optional>
#include <string>

namespace winclipboardx {

enum class ItemKind {
    Text,
    Image,
};

enum class FavoriteSortMode {
    RecentUpdated,
    RecentlyUsed,
};

enum class HistorySortMode {
    ListOrder,
    FirstCaptured,
    LastActivity,
};

// Equal owners identify the same ordered first-page projections, without
// keeping their contents, search word or database handle alive.
struct HistoryListIdentity {};

inline const wchar_t* ToStorageValue(const ItemKind kind) {
    return kind == ItemKind::Image ? L"image" : L"text";
}

inline ItemKind ItemKindFromStorage(const std::wstring& value) {
    return value == L"image" ? ItemKind::Image : ItemKind::Text;
}

struct HistoryItem {
    long long id{};
    ItemKind kind{ItemKind::Text};
    std::wstring textContent;
    std::wstring imageRelPath;
    std::wstring thumbRelPath;
    std::wstring legacyContentType;
    std::wstring sourceApp;
    std::wstring dedupKey;
    bool pinned{false};
    int pasteCount{0};
    long long orderRank{};
    long long createdAt{};
    long long updatedAt{};
    std::optional<long long> importedLegacyId;
    std::wstring importedLegacyUuid;
    // Query-only display context. Never replaces the persisted clipboard payload.
    std::wstring searchPreview;
};

struct FavoriteItem {
    std::wstring id;
    std::optional<long long> sourceHistoryId;
    std::wstring title;
    std::wstring note;
    ItemKind kind{ItemKind::Text};
    std::wstring textContent;
    std::wstring imageRelPath;
    std::wstring thumbRelPath;
    std::wstring groupName;
    long long orderRank{};
    int pasteCount{0};
    long long createdAt{};
    long long updatedAt{};
    std::wstring searchPreview;
    bool pinned{false};
};

}  // namespace winclipboardx
