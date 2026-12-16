#pragma once

#include "core/Models.h"
#include "storage/Database.h"
#include "storage/HistoryRepository.h"

#include <optional>
#include <vector>

namespace winclipboardx {

struct FavoritesQueryPage {
    int totalCount = 0;
    std::vector<FavoriteItem> items;
    std::vector<std::wstring> groupNames;

    bool empty() const noexcept { return items.empty(); }
    size_t size() const noexcept { return items.size(); }
    const FavoriteItem& operator[](const size_t index) const { return items[index]; }
    const FavoriteItem& front() const { return items.front(); }
    auto begin() const noexcept { return items.begin(); }
    auto end() const noexcept { return items.end(); }
};

class FavoritesRepository {
public:
    explicit FavoritesRepository(Database& db);

    void InsertText(
        const std::wstring& id,
        const std::wstring& title,
        const std::wstring& note,
        const std::wstring& text,
        const std::wstring& groupName,
        long long timestamp);

    bool SetPinned(const std::wstring& id, bool pinned);
    bool DeleteById(const std::wstring& id);
    bool UpdateTitleAndNote(
        const std::wstring& id,
        const std::wstring& title,
        const std::wstring& note,
        const std::optional<std::wstring>& textContent = std::nullopt,
        const std::optional<std::wstring>& groupName = std::nullopt);
    void ToggleFromHistory(HistoryRepository& history, long long historyId, long long now);
    FavoritesQueryPage SearchPage(
        int offset,
        int limit,
        const std::wstring& query,
        const std::wstring& groupFilter = L"",
        FavoriteSortMode sortMode = FavoriteSortMode::RecentUpdated,
        int textPreviewLength = 0) const;
    void IncrementPasteCount(const std::wstring& id, long long now);
    std::optional<FavoriteItem> GetById(const std::wstring& id) const;
    // Only identity, kind, full text and image paths are populated.
    std::optional<FavoriteItem> GetForPaste(const std::wstring& id) const;
    std::optional<FavoriteItem> GetBySourceHistoryId(long long historyId) const;

private:
    struct CountCache {
        DatabaseChangeToken token;
        std::wstring query;
        std::wstring groupFilter;
        int totalCount = 0;
        bool useCjkCandidates = false;
        std::vector<long long> matchedIds;
    };
    struct GroupCache {
        DatabaseChangeToken token;
        std::vector<std::wstring> names;
    };

    Database& db_;
    mutable std::optional<CountCache> countCache_;
    mutable std::optional<GroupCache> groupCache_;
};

}  // namespace winclipboardx
