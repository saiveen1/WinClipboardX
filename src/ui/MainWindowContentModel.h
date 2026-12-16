#pragma once

#include <functional>
#include <map>
#include <memory>
#include <set>
#include <utility>

#include "app/ClipboardController.h"
#include "core/PopupState.h"

namespace winclipboardx {

struct ActivePageItemMetadata {
    PopupTab tab = PopupTab::History;
    ItemKind kind = ItemKind::Text;
    bool pinned = false;
    std::optional<long long> historyId;
    std::optional<std::wstring> favoriteId;
    std::wstring title;
    std::wstring note;
    std::wstring textContent;
    std::wstring imageRelPath;
    std::wstring thumbRelPath;
    std::wstring groupName;
    std::wstring sourceApp;
    int pasteCount = 0;
    bool imported = false;
    std::wstring searchPreview;
    long long createdAt = 0;
    long long updatedAt = 0;
    bool contextAnchor = false;
};

class MainWindowContentModel {
public:
    using RefreshObserver = std::function<void()>;
    using PageObserver = std::function<void(int firstRow, int lastRow)>;
    static constexpr int kDefaultPageSize = 200;
    static constexpr int kDefaultPrefetchPageCount = 1;

    explicit MainWindowContentModel(
        ClipboardPageLoader& controller,
        ClipboardPageRequest request = {});
    ~MainWindowContentModel();
    using PageLoaderFactory = std::function<std::unique_ptr<ClipboardPageLoader>()>;
    void EnableAsync(PageLoaderFactory factory, std::function<void()> notifyReady);
    void StopAsync();
    void DrainAsyncResults();
    bool IsAsync() const noexcept;
    bool IsLoading() const noexcept;
    const std::wstring& LastError() const noexcept;
    void SetVisible(bool visible);
    void MarkDirty();
    void EnsureFresh();
    bool CanResumeHistory(int selection) const noexcept;
    bool IsRestoringHistorySelection() const noexcept;
    std::optional<int> TakeRestoredHistoryIndex();

    PopupTab ActiveTab() const noexcept;
    const std::wstring& Search() const noexcept;
    const ClipboardPageRequest& Request() const noexcept;
    const HistoryPageResult& HistoryPage() const noexcept;
    const FavoritesPageResult& FavoritesPage() const noexcept;
    const std::vector<std::wstring>& AvailableFavoriteGroups() const noexcept;
    const std::wstring& FavoriteGroupFilter() const noexcept;
    FavoriteSortMode FavoriteSortModeSelection() const noexcept;
    // Unlike ActivePageItemAt, this lookup never queues a load for a trimmed page.
    bool IsHistoryItemResident(int index, long long id) const noexcept;
    std::optional<ActivePageItemMetadata> ActivePageItemAt(int index) const;
    std::optional<ActivePageItemMetadata> ActivePageItemForEdit(int index) const;
    // Shared with the visible preview; invalidating the selection cannot invalidate a window callback.
    std::shared_ptr<const std::wstring> PreviewTextFor(const ActivePageItemMetadata& item);
    bool TextPreviewFailed() const noexcept;
    void ClearTextPreview();
    int RowCount() const noexcept;
    void PrimeVisibleRange(int firstIndex, int lastIndex) const;
    bool ExecuteItemAt(int index, bool moveToTop, long long now);
    bool ExecuteItem(const ActivePageItemMetadata& item, bool moveToTop, long long now);
    bool ExecuteHistoryItemAt(int index, bool moveToTop, long long now);
    std::optional<FavoriteItem> UpdateFavoriteAt(
        int index,
        const std::wstring& title,
        const std::wstring& note,
        const std::optional<std::wstring>& textContent = std::nullopt,
        const std::optional<std::wstring>& groupName = std::nullopt);
    std::optional<FavoriteItem> UpdateFavoriteById(
        std::wstring id, const std::wstring& title, const std::wstring& note,
        const std::optional<std::wstring>& textContent = std::nullopt,
        const std::optional<std::wstring>& groupName = std::nullopt);
    bool DeleteHistoryAt(int index);
    bool SetFavoritePinned(const std::wstring& id, bool pinned);
    bool DeleteFavoriteAt(int index);
    std::optional<FavoriteToggleResult> ToggleFavoriteFromHistoryAt(int index, long long now);
    std::optional<HistoryItem> TogglePinnedHistoryAt(int index, long long now);

    void Refresh();
    void SwitchTab(PopupTab tab);
    void SetSearch(std::wstring value);
    void PrimeSearchCount(const std::wstring& prefix);
    bool ShowHistoryContext(int index, HistorySortMode sortMode);
    bool ReturnFromHistoryContext();
    bool InHistoryContext() const noexcept;
    void SetFavoriteGroupFilter(std::wstring value);
    void SetFavoriteSortMode(FavoriteSortMode mode);
    void ToggleFavoriteSortMode();
    void SetRefreshObserver(RefreshObserver observer, RefreshObserver previewOnly = {}, PageObserver addedPage = {});

private:
    template<class Page>
    struct CacheState {
        using Rows = decltype(Page::items);
        int totalCount = 0;
        bool countKnown = false;
        Page latest{}; // Stable public reference, even when its cache entry is trimmed.
        int latestIndex = -1;
        std::map<int, Rows> pages;

        void Adopt(int index, Page&& page) {
            // Map membership determines residency; latest owns its entry's rows.
            pages.insert_or_assign(index, Rows{});
            if (latestIndex != index) {
                auto old = pages.find(latestIndex);
                if (old != pages.end()) old->second = std::move(latest.items);
            }
            latest = std::move(page);
            latestIndex = index;
            countKnown = true;
        }

        const typename Rows::value_type* ItemAt(int index, int row) const {
            auto it = pages.find(index);
            if (it == pages.end()) return nullptr;
            const auto& rows = index == latestIndex ? latest.items : it->second;
            return row >= 0 && row < static_cast<int>(rows.size()) ? &rows[row] : nullptr;
        }

        void Trim(int first, int last) {
            pages.erase(pages.begin(), pages.lower_bound(first));
            pages.erase(pages.upper_bound(last), pages.end());
        }
    };

    int EffectivePageSize() const noexcept;
    int PageIndexForRow(int index) const noexcept;
    int PageOffsetForRow(int index) const noexcept;
    int ClampAnchorIndex(int index) const noexcept;
    void ResetCaches() const;
    void RefreshWindowAroundAnchor() const;
    void PrimePageRange(int firstPageIndex, int lastPageIndex) const;
    void LoadHistoryPage(int pageIndex) const;
    void LoadFavoritesPage(int pageIndex) const;
    const HistoryItem* HistoryItemAt(int index) const;
    const FavoriteItem* FavoriteItemAt(int index) const;
    void NotifyRefreshObserver() const;
    void QueuePage(int pageIndex) const;
    void SetAsyncPageRange(int firstPage, int lastPage) const;
    void BeginAsyncGeneration();
    void FailHistorySelectionRestore();
    struct AsyncState;

    ClipboardPageLoader& controller_;
    PopupTab activeTab_ = PopupTab::History;
    ClipboardPageRequest request_{};
    mutable CacheState<HistoryPageResult> historyCache_{};
    mutable CacheState<FavoritesPageResult> favoritesCache_{};
    mutable int anchorIndex_ = 0;
    RefreshObserver refreshObserver_{};
    RefreshObserver previewOnlyObserver_{};
    PageObserver addedPageObserver_{};
    std::unique_ptr<AsyncState> async_;
    mutable std::set<int> pendingPages_;
    mutable std::set<int> failedPages_;
    mutable int desiredFirstPage_ = 0;
    mutable int desiredLastPage_ = 0;
    std::wstring lastError_;
    std::optional<long long> previewHistoryId_;
    std::optional<std::wstring> previewFavoriteId_;
    std::shared_ptr<const std::wstring> previewText_;
    bool previewRequested_ = false;
    bool previewFailed_ = false;
    bool visible_ = true;
    bool dirty_ = true;
    bool replaceCachesOnResult_ = false;
    std::optional<long long> restoreHistoryId_;
    std::optional<long long> failedRestoreHistoryId_;
    std::optional<int> restoredHistoryIndex_;
    struct HistoryContextReturn {
        PopupTab tab;
        ClipboardPageRequest request;
        long long historyId;
    };
    std::optional<HistoryContextReturn> historyContextReturn_;
    std::optional<long long> contextAnchorId_;
};

}  // namespace winclipboardx
