#pragma once

#include "core/Models.h"

#include <optional>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace winclipboardx {

class FavoritesRepository;
class HistoryRepository;
class HistoryPrimeHandoff;
class PasteService;

struct ClipboardPageRequest {
    int offset = 0;
    int limit = 50;
    std::wstring query;
    std::wstring groupFilter;
    FavoriteSortMode favoriteSortMode = FavoriteSortMode::RecentUpdated;
    HistorySortMode historySortMode = HistorySortMode::ListOrder;
    int primeHistoryRows = 0; // First-page range for one optional background excerpt, not a result limit.
    std::shared_ptr<HistoryPrimeHandoff> primeHandoff;
};

struct HistoryPageResult {
    ClipboardPageRequest request{};
    int totalCount = 0;
    std::vector<HistoryItem> items;
    std::shared_ptr<const HistoryListIdentity> listIdentity{};
};

struct FavoritesPageResult {
    ClipboardPageRequest request{};
    int totalCount = 0;
    std::vector<FavoriteItem> items;
    std::vector<std::wstring> availableGroups;
};

struct FavoriteToggleResult {
    bool isFavorite = false;
    std::optional<FavoriteItem> favorite;
};

class ClipboardPageLoader {
public:
    virtual ~ClipboardPageLoader() = default;

    virtual HistoryPageResult LoadHistoryPage(const ClipboardPageRequest& request) const = 0;
    virtual HistoryPageResult LoadImagePage(const ClipboardPageRequest& request) const = 0;
    virtual FavoritesPageResult LoadFavoritesPage(const ClipboardPageRequest& request) const = 0;
    virtual void SetCancellationCheck(std::function<bool()> check) {}
    virtual std::optional<int> FindHistoryItemIndex(long long id, const ClipboardPageRequest& request,
                                                  bool imagesOnly) const { return std::nullopt; }
    virtual std::optional<HistoryItem> GetHistoryItemById(long long id) const { return std::nullopt; }
    virtual std::optional<FavoriteItem> GetFavoriteItemById(const std::wstring& id) const {
        return std::nullopt;
    }
    virtual std::optional<std::wstring> LoadPreviewText(long long id) const;
    virtual std::optional<std::wstring> LoadPreviewText(const std::wstring& favoriteId) const;
    virtual std::shared_ptr<const std::wstring> LoadSharedHistoryPreviewText(long long id) const;
    virtual bool DeleteHistoryItem(long long historyId) {
        return false;
    }
    virtual bool PasteHistoryItem(long long id, bool moveToTop, long long now) = 0;
    virtual bool PasteFavoriteItem(const std::wstring& favoriteId) {
        return false;
    }
    virtual bool SetFavoritePinned(const std::wstring& favoriteId, bool pinned) { return false; }
    virtual bool DeleteFavoriteItem(const std::wstring& favoriteId) {
        return false;
    }
    virtual FavoriteToggleResult ToggleFavoriteFromHistory(long long historyId, long long now) = 0;
    virtual std::optional<HistoryItem> TogglePinnedHistoryItem(long long historyId, long long now) {
        return std::nullopt;
    }
    virtual std::optional<FavoriteItem> UpdateFavoriteTitleAndNote(
        const std::wstring& favoriteId,
        const std::wstring& title,
        const std::wstring& note,
        const std::optional<std::wstring>& textContent = std::nullopt,
        const std::optional<std::wstring>& groupName = std::nullopt) {
        return std::nullopt;
    }
};

class ClipboardController : public ClipboardPageLoader {
public:
    ClipboardController(HistoryRepository& history, FavoritesRepository& favorites, PasteService& pasteService);

    HistoryPageResult LoadHistoryPage(const ClipboardPageRequest& request) const override;
    HistoryPageResult LoadImagePage(const ClipboardPageRequest& request) const override;
    std::optional<int> FindHistoryItemIndex(long long id, const ClipboardPageRequest& request,
                                          bool imagesOnly) const override;
    FavoritesPageResult LoadFavoritesPage(const ClipboardPageRequest& request) const override;
    std::optional<HistoryItem> GetHistoryItemById(long long id) const override;
    std::optional<FavoriteItem> GetFavoriteItemById(const std::wstring& id) const override;
    bool DeleteHistoryItem(long long historyId) override;
    bool PasteHistoryItem(long long id, bool moveToTop, long long now) override;
    bool PasteFavoriteItem(const std::wstring& favoriteId) override;
    bool SetFavoritePinned(const std::wstring& favoriteId, bool pinned) override;
    bool DeleteFavoriteItem(const std::wstring& favoriteId) override;
    FavoriteToggleResult ToggleFavoriteFromHistory(long long historyId, long long now) override;
    std::optional<HistoryItem> TogglePinnedHistoryItem(long long historyId, long long now) override;
    std::optional<FavoriteItem> UpdateFavoriteTitleAndNote(
        const std::wstring& favoriteId,
        const std::wstring& title,
        const std::wstring& note,
        const std::optional<std::wstring>& textContent = std::nullopt,
        const std::optional<std::wstring>& groupName = std::nullopt) override;

private:
    HistoryRepository& history_;
    FavoritesRepository& favorites_;
    PasteService& pasteService_;
};

}  // namespace winclipboardx
