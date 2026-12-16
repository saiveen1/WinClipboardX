#include "ui/UiLanguage.h"
#include "ui/MainWindowContentModel.h"
#include "core/HistoryPrimeHandoff.h"

#include <algorithm>
#include <utility>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <stdexcept>

namespace winclipboardx {

struct MainWindowContentModel::AsyncState {
    struct Job {
        unsigned long long generation;
        PopupTab tab;
        int pageIndex;
        ClipboardPageRequest request;
        std::optional<long long> restoreHistoryId;
        std::optional<unsigned long long> previewToken;
        std::optional<long long> historyId;
        std::optional<std::wstring> favoriteId;
    };
    struct Result {
        Job job;
        HistoryPageResult history;
        FavoritesPageResult favorites;
        std::wstring error;
        std::optional<int> restoredIndex;
        std::shared_ptr<const std::wstring> previewText;
    };
    std::mutex mutex;
    std::condition_variable available;
    std::deque<Job> jobs;
    std::deque<Result> results;
    std::atomic<unsigned long long> generation{0};
    std::atomic<unsigned long long> previewToken{0}; // Changing selection must not cancel unrelated page/count jobs.
    std::atomic<bool> stopping{false};
    std::weak_ptr<HistoryPrimeHandoff> pendingPrime; // UI only; never carry a hint across two dispatches.
    void InvalidateGeneration() noexcept { pendingPrime.reset(); ++previewToken; ++generation; }
    std::thread worker;
};

MainWindowContentModel::MainWindowContentModel(
    ClipboardPageLoader& controller,
    ClipboardPageRequest request)
    : controller_(controller),
      request_(std::move(request)) {
    if (request_.limit <= 0) {
        request_.limit = kDefaultPageSize;
    }
}

MainWindowContentModel::~MainWindowContentModel() { StopAsync(); }

void MainWindowContentModel::EnableAsync(PageLoaderFactory factory, std::function<void()> notifyReady) {
    StopAsync();
    if (!factory) return;
    async_ = std::make_unique<AsyncState>();
    auto* state = async_.get();
    state->worker = std::thread([state, factory = std::move(factory), notify = std::move(notifyReady)] {
        std::unique_ptr<ClipboardPageLoader> loader;
        for (;;) {
            AsyncState::Job job;
            {
                std::unique_lock<std::mutex> lock(state->mutex);
                state->available.wait(lock, [&] { return state->stopping || !state->jobs.empty(); });
                if (state->stopping) break;
                job = std::move(state->jobs.front());
                state->jobs.pop_front();
            }
            AsyncState::Result result;
            result.job = job;
            // Both epochs advance on refresh/stop; only previews also expire when selection changes.
            const auto obsolete = [epoch = job.previewToken ? &state->previewToken : &state->generation,
                                   expected = job.previewToken.value_or(job.generation)] {
                return epoch->load(std::memory_order_relaxed) != expected;
            };
            try {
                if (!loader) loader = factory();
                if (!loader) throw std::runtime_error("Page loader unavailable");
                if (job.request.limit == 0 && job.request.primeHandoff) {
                    // Only a zero-row hint can finish the same count or a matching excerpt.
                    // Acquiring the generation publishes the UI's one-shot successor to this worker.
                    const std::weak_ptr<HistoryPrimeHandoff> hint = job.request.primeHandoff;
                    loader->SetCancellationCheck([state, expected = job.generation, hint] {
                        const auto current = state->generation.load(std::memory_order_acquire);
                        if (current == expected) return false;
                        const auto prime = hint.lock();
                        return current != expected + 1 || !prime || !prime->CanFinish();
                    });
                } else loader->SetCancellationCheck(obsolete);
                if (state->stopping || obsolete()) continue;
                if (job.previewToken) {
                    if (job.favoriteId) {
                        auto text = loader->LoadPreviewText(*job.favoriteId);
                        if (text) result.previewText = std::make_shared<const std::wstring>(std::move(*text));
                    } else if (job.historyId) {
                        result.previewText = loader->LoadSharedHistoryPreviewText(*job.historyId);
                    }
                } else {
                    if (job.restoreHistoryId) {
                        result.restoredIndex = loader->FindHistoryItemIndex(
                            *job.restoreHistoryId, job.request, job.tab == PopupTab::Images);
                        if (!result.restoredIndex) throw std::runtime_error("History selection no longer exists");
                        job.request.offset = (*result.restoredIndex / job.request.limit) * job.request.limit;
                    }
                    if (job.tab == PopupTab::Favorites) result.favorites = loader->LoadFavoritesPage(job.request);
                    else if (job.tab == PopupTab::Images) result.history = loader->LoadImagePage(job.request);
                    else result.history = loader->LoadHistoryPage(job.request);
                    if (job.restoreHistoryId) {
                        const auto selected = std::find_if(result.history.items.begin(), result.history.items.end(),
                            [&](const HistoryItem& item) { return item.id == *job.restoreHistoryId; });
                        if (selected == result.history.items.end())
                            throw std::runtime_error("History changed while restoring selection");
                        result.job.request.offset = job.request.offset;
                        result.restoredIndex = job.request.offset +
                            static_cast<int>(std::distance(result.history.items.begin(), selected));
                    }
                }
            } catch (...) {
                result.error = UiText(L"Unable to load clipboard history. Try searching again.", L"无法加载剪贴板历史，请重新搜索后再试。");
            }
            // A zero-limit job primes the worker's caches and never publishes results.
            if (job.request.limit == 0 || state->stopping || obsolete()) continue;
            bool wake = false;
            {
                std::lock_guard<std::mutex> lock(state->mutex);
                if (state->stopping || obsolete()) continue;
                wake = state->results.empty();
                state->results.push_back(std::move(result));
            }
            if (wake && notify) notify();
        }
    });
    ResetCaches();
    dirty_ = true;
}

void MainWindowContentModel::StopAsync() {
    ClearTextPreview();
    if (!async_) return;
    {
        // Publish the wait predicate under its mutex so an idle worker cannot miss the stop notification.
        const std::lock_guard lock(async_->mutex);
        async_->stopping = true;
        async_->InvalidateGeneration();
    }
    async_->available.notify_all();
    if (async_->worker.joinable()) async_->worker.join();
    async_.reset();
    pendingPages_.clear();
    failedPages_.clear();
    restoreHistoryId_.reset();
    failedRestoreHistoryId_.reset();
    restoredHistoryIndex_.reset();
}

bool MainWindowContentModel::IsAsync() const noexcept { return async_ != nullptr; }
bool MainWindowContentModel::IsLoading() const noexcept { return !pendingPages_.empty(); }
const std::wstring& MainWindowContentModel::LastError() const noexcept { return lastError_; }
void MainWindowContentModel::SetVisible(const bool visible) {
    if (!visible) ClearTextPreview();
    if (visible && !visible_ && (!failedPages_.empty() || failedRestoreHistoryId_)) dirty_ = true;
    if (visible && !visible_ && async_ && dirty_) {
        // Drop stale action and preview sources. Keep the virtual count, viewport,
        // favorite groups and any explicit history selection or return request.
        const auto dropRows = [](auto& cache) {
            cache.pages.clear();
            cache.latest.items.clear();
            cache.latestIndex = -1;
        };
        if (activeTab_ == PopupTab::Favorites) {
            dropRows(favoritesCache_);
        } else {
            dropRows(historyCache_);
            historyCache_.latest.listIdentity.reset();
        }
    }
    if (!visible && visible_ && async_) {
        if (!pendingPages_.empty() || !failedPages_.empty() || failedRestoreHistoryId_) dirty_ = true;
        BeginAsyncGeneration();
    }
    visible_ = visible;
}

// SetVisible(true) and EnsureFresh must leave the existing rows intact.
// Check residency without requesting a page while the popup is hidden.
bool MainWindowContentModel::CanResumeHistory(const int selection) const noexcept {
    return async_ && !visible_ && !dirty_ && !replaceCachesOnResult_ &&
        activeTab_ == PopupTab::History && request_.historySortMode == HistorySortMode::ListOrder &&
        !InHistoryContext() && !restoreHistoryId_ && !restoredHistoryIndex_ && !failedRestoreHistoryId_ &&
        pendingPages_.empty() && failedPages_.empty() && lastError_.empty() &&
        historyCache_.countKnown && selection >= 0 && selection < historyCache_.totalCount &&
        historyCache_.ItemAt(0, 0) &&
        historyCache_.ItemAt(PageIndexForRow(selection), selection - PageOffsetForRow(selection));
}

bool MainWindowContentModel::IsRestoringHistorySelection() const noexcept { return restoreHistoryId_.has_value(); }
std::optional<int> MainWindowContentModel::TakeRestoredHistoryIndex() {
    return std::exchange(restoredHistoryIndex_, std::nullopt);
}
void MainWindowContentModel::MarkDirty() {
    ClearTextPreview();
    dirty_ = true;
    if (visible_) Refresh();
}
void MainWindowContentModel::EnsureFresh() {
    if (!async_ || dirty_) Refresh();
}

void MainWindowContentModel::BeginAsyncGeneration() {
    if (!async_) return;
    async_->InvalidateGeneration();
    std::lock_guard<std::mutex> lock(async_->mutex);
    async_->jobs.clear();
    async_->results.clear();
    pendingPages_.clear();
    failedPages_.clear();
    lastError_.clear();
}

void MainWindowContentModel::SetAsyncPageRange(const int firstPage, const int lastPage) const {
    desiredFirstPage_ = firstPage;
    desiredLastPage_ = lastPage;
    if (!async_) return;
    const auto outside = [firstPage, lastPage](const int page) {
        return page < firstPage || page > lastPage;
    };
    // A scrollbar jump supersedes queued prefetch work, but an active query may
    // still complete. Drain ignores that result unless it is wanted again.
    std::lock_guard<std::mutex> lock(async_->mutex);
    for (auto it = async_->jobs.begin(); it != async_->jobs.end();) {
        if (!it->previewToken && outside(it->pageIndex)) {
            pendingPages_.erase(it->pageIndex);
            it = async_->jobs.erase(it);
        } else ++it;
    }
    for (auto it = async_->results.begin(); it != async_->results.end();) {
        if (!it->job.previewToken && outside(it->job.pageIndex)) {
            pendingPages_.erase(it->job.pageIndex);
            it = async_->results.erase(it);
        } else ++it;
    }
}

void MainWindowContentModel::QueuePage(const int pageIndex) const {
    if (!async_ || !visible_ || failedRestoreHistoryId_ || pageIndex < desiredFirstPage_ || pageIndex > desiredLastPage_ ||
        failedPages_.count(pageIndex) != 0 || pendingPages_.count(pageIndex) != 0) return;
    auto request = request_;
    request.offset = pageIndex * EffectivePageSize();
    request.limit = EffectivePageSize();
    pendingPages_.insert(pageIndex);
    {
        std::lock_guard<std::mutex> lock(async_->mutex);
        async_->jobs.push_back({async_->generation.load(), activeTab_, pageIndex, std::move(request), restoreHistoryId_});
    }
    async_->available.notify_one();
}

void MainWindowContentModel::PrimeSearchCount(const std::wstring& prefix) {
    if (!async_ || !visible_ || !pendingPages_.empty() || restoreHistoryId_) return;
    auto request = request_;
    request.offset = request.limit = 0;
    request.query = prefix;
    if (activeTab_ == PopupTab::History) request.primeHistoryRows = EffectivePageSize();
    {
        std::lock_guard<std::mutex> lock(async_->mutex);
        if (!async_->jobs.empty()) return; // Never displace visible work.
        if (request.primeHistoryRows > 0 && prefix.size() == 4) {
            request.primeHandoff = std::make_shared<HistoryPrimeHandoff>(prefix);
            async_->pendingPrime = request.primeHandoff;
        }
        async_->jobs.push_back({async_->generation.load(), activeTab_, -1, std::move(request), std::nullopt});
    }
    async_->available.notify_one();
}

void MainWindowContentModel::DrainAsyncResults() {
    if (!async_) return;
    std::deque<AsyncState::Result> results;
    {
        std::lock_guard<std::mutex> lock(async_->mutex);
        results.swap(async_->results);
    }
    bool changed = false;
    bool previewChanged = false;
    bool oneExtraPage = !replaceCachesOnResult_ && activeTab_ == PopupTab::History &&
        historyCache_.countKnown && lastError_.empty();
    int firstRow = 0;
    for (auto& result : results) {
        if (result.job.generation != async_->generation || result.job.tab != activeTab_) continue;
        if (result.job.previewToken) {
            if (*result.job.previewToken != async_->previewToken || !previewRequested_) continue;
            previewFailed_ = !result.error.empty() || !result.previewText;
            previewText_ = std::move(result.previewText);
            previewChanged = true;
            continue;
        }
        pendingPages_.erase(result.job.pageIndex);
        if (!result.job.restoreHistoryId &&
            (result.job.pageIndex < desiredFirstPage_ || result.job.pageIndex > desiredLastPage_)) continue;
        firstRow = result.job.request.offset;
        oneExtraPage = oneExtraPage && !changed && !result.job.restoreHistoryId && result.error.empty() &&
            result.history.totalCount == RowCount() && firstRow >= 0 && firstRow < RowCount();
        changed = true;
        if (!result.error.empty()) {
            if (result.job.restoreHistoryId) {
                FailHistorySelectionRestore();
            } else {
                failedPages_.insert(result.job.pageIndex);
                lastError_ = std::move(result.error);
            }
            continue;
        }
        if (result.job.restoreHistoryId) {
            restoredHistoryIndex_ = result.restoredIndex;
            restoreHistoryId_.reset();
            if (result.restoredIndex) {
                anchorIndex_ = *result.restoredIndex;
                result.job.pageIndex = PageIndexForRow(anchorIndex_);
                SetAsyncPageRange(result.job.pageIndex, result.job.pageIndex);
            }
        }
        if (replaceCachesOnResult_) {
            ResetCaches();
            replaceCachesOnResult_ = false;
        }
        int count = 0;
        if (activeTab_ == PopupTab::Favorites) {
            favoritesCache_.Adopt(result.job.pageIndex, std::move(result.favorites));
            count = favoritesCache_.totalCount = std::max(0, FavoritesPage().totalCount);
        } else {
            historyCache_.Adopt(result.job.pageIndex, std::move(result.history));
            count = historyCache_.totalCount = std::max(0, HistoryPage().totalCount);
        }
        if (count > 0 && result.job.request.offset >= count) {
            anchorIndex_ = count - 1;
            SetAsyncPageRange(PageIndexForRow(anchorIndex_), PageIndexForRow(anchorIndex_));
            QueuePage(PageIndexForRow(anchorIndex_));
        }
    }
    // A viewport jump may retire the only refresh job while old rows are still
    // shown. Ensure the new viewport eventually receives the refreshed snapshot.
    if (replaceCachesOnResult_ && pendingPages_.empty() && RowCount() > 0) {
        QueuePage(PageIndexForRow(ClampAnchorIndex(anchorIndex_)));
    }
    if (changed) {
        // Use exactly the range requested by prefetch. A viewport straddling a
        // page boundary needs both visible pages plus their two neighbours.
        historyCache_.Trim(desiredFirstPage_, desiredLastPage_);
        favoritesCache_.Trim(desiredFirstPage_, desiredLastPage_);
        if (oneExtraPage && addedPageObserver_) {
            const int rows = std::min(EffectivePageSize(), RowCount() - firstRow);
            addedPageObserver_(firstRow, firstRow + rows - 1);
        } else NotifyRefreshObserver();
    } else if (previewChanged) {
        if (previewOnlyObserver_) previewOnlyObserver_();
        else NotifyRefreshObserver();
    }
}

std::shared_ptr<const std::wstring> MainWindowContentModel::PreviewTextFor(const ActivePageItemMetadata& item) {
    const auto historyId = item.tab == PopupTab::Favorites ? std::optional<long long>{} : item.historyId;
    const auto favoriteId = item.tab == PopupTab::Favorites ? item.favoriteId : std::optional<std::wstring>{};
    if (item.kind != ItemKind::Text || !visible_) {
        ClearTextPreview();
        return nullptr;
    }
    if (historyId != previewHistoryId_ || favoriteId != previewFavoriteId_) {
        ClearTextPreview();
        previewHistoryId_ = historyId;
        previewFavoriteId_ = favoriteId;
    }
    // Production async pages project 512 SQLite characters; UTF-16 may use more units.
    if (!async_ || item.textContent.size() < 512) {
        if (!previewText_ || *previewText_ != item.textContent) {
            ClearTextPreview();
            previewHistoryId_ = historyId;
            previewFavoriteId_ = favoriteId;
            previewText_ = std::make_shared<const std::wstring>(item.textContent);
        }
        return previewText_;
    }
    if (!historyId && !favoriteId) return nullptr;
    if (previewRequested_) return previewText_;
    previewRequested_ = true;
    AsyncState::Job job{async_->generation.load(), item.tab, 0, request_, std::nullopt};
    job.previewToken = async_->previewToken.load();
    job.historyId = historyId;
    job.favoriteId = favoriteId;
    {
        std::lock_guard<std::mutex> lock(async_->mutex);
        async_->jobs.push_front(std::move(job));
    }
    async_->available.notify_one();
    return nullptr;
}

bool MainWindowContentModel::TextPreviewFailed() const noexcept { return previewFailed_; }

void MainWindowContentModel::ClearTextPreview() {
    if (async_) ++async_->previewToken;
    previewHistoryId_.reset();
    previewFavoriteId_.reset();
    previewText_.reset();
    previewRequested_ = false;
    previewFailed_ = false;
    if (!async_) return;
    std::lock_guard<std::mutex> lock(async_->mutex);
    auto isPreview = [](const auto& job) { return job.previewToken.has_value(); };
    async_->jobs.erase(std::remove_if(async_->jobs.begin(), async_->jobs.end(), isPreview), async_->jobs.end());
    async_->results.erase(std::remove_if(async_->results.begin(), async_->results.end(),
        [&](const auto& result) { return isPreview(result.job); }), async_->results.end());
}

std::optional<ActivePageItemMetadata> MainWindowContentModel::ActivePageItemForEdit(const int index) const {
    auto metadata = ActivePageItemAt(index);
    if (!metadata || !metadata->favoriteId || !async_) return metadata;
    const auto full = controller_.GetFavoriteItemById(*metadata->favoriteId);
    if (!full) return std::nullopt;
    metadata->title = full->title;
    metadata->note = full->note;
    metadata->textContent = full->textContent;
    metadata->groupName = full->groupName;
    return metadata;
}

PopupTab MainWindowContentModel::ActiveTab() const noexcept {
    return activeTab_;
}

const std::wstring& MainWindowContentModel::Search() const noexcept {
    return request_.query;
}

const ClipboardPageRequest& MainWindowContentModel::Request() const noexcept {
    return request_;
}

const HistoryPageResult& MainWindowContentModel::HistoryPage() const noexcept {
    return historyCache_.latest;
}

const FavoritesPageResult& MainWindowContentModel::FavoritesPage() const noexcept {
    return favoritesCache_.latest;
}

const std::vector<std::wstring>& MainWindowContentModel::AvailableFavoriteGroups() const noexcept {
    return FavoritesPage().availableGroups;
}

const std::wstring& MainWindowContentModel::FavoriteGroupFilter() const noexcept {
    return request_.groupFilter;
}

FavoriteSortMode MainWindowContentModel::FavoriteSortModeSelection() const noexcept {
    return request_.favoriteSortMode;
}

bool MainWindowContentModel::IsHistoryItemResident(int index, long long id) const noexcept {
    if (activeTab_ != PopupTab::History || index < 0 || index >= RowCount()) return false;
    const auto* item = historyCache_.ItemAt(PageIndexForRow(index), index - PageOffsetForRow(index));
    return item && item->id == id;
}

std::optional<ActivePageItemMetadata> MainWindowContentModel::ActivePageItemAt(const int index) const {
    if (!async_) anchorIndex_ = ClampAnchorIndex(index);
    if (activeTab_ == PopupTab::Favorites) {
        const auto* item = FavoriteItemAt(index);
        if (item == nullptr) {
            return std::nullopt;
        }

        ActivePageItemMetadata metadata;
        metadata.tab = PopupTab::Favorites;
        metadata.pinned = item->pinned;
        metadata.kind = item->kind;
        metadata.favoriteId = item->id;
        metadata.title = item->title;
        metadata.note = item->note;
        metadata.textContent = item->textContent;
        metadata.imageRelPath = item->imageRelPath;
        metadata.thumbRelPath = item->thumbRelPath;
        metadata.groupName = item->groupName;
        metadata.pasteCount = item->pasteCount;
        metadata.searchPreview = item->searchPreview;
        return metadata;
    }

    const auto* item = HistoryItemAt(index);
    if (item == nullptr) {
        return std::nullopt;
    }

    ActivePageItemMetadata metadata;
    metadata.tab = activeTab_;
    metadata.kind = item->kind;
    metadata.historyId = item->id;
    metadata.pinned = item->pinned;
    metadata.textContent = item->textContent;
    metadata.imageRelPath = item->imageRelPath;
    metadata.thumbRelPath = item->thumbRelPath;
    metadata.sourceApp = item->sourceApp;
    metadata.pasteCount = item->pasteCount;
    metadata.imported = item->importedLegacyId.has_value() || !item->importedLegacyUuid.empty();
    metadata.searchPreview = item->searchPreview;
    metadata.createdAt = item->createdAt;
    metadata.updatedAt = item->updatedAt;
    metadata.contextAnchor = contextAnchorId_ == item->id;
    return metadata;
}

int MainWindowContentModel::RowCount() const noexcept {
    return activeTab_ == PopupTab::Favorites
               ? favoritesCache_.totalCount
               : historyCache_.totalCount;
}

void MainWindowContentModel::PrimeVisibleRange(const int firstIndex, const int lastIndex) const {
    if (restoreHistoryId_) return;
    if (RowCount() <= 0) {
        return;
    }

    anchorIndex_ = ClampAnchorIndex(firstIndex);
    const auto firstPage = std::max(0, PageIndexForRow(anchorIndex_) - kDefaultPrefetchPageCount);
    const auto lastPage = std::min(PageIndexForRow(RowCount() - 1),
        std::max(firstPage, PageIndexForRow(std::min(lastIndex, RowCount() - 1)) + kDefaultPrefetchPageCount));
    if (async_) {
        SetAsyncPageRange(firstPage, lastPage);
        // Visible data goes ahead of neighbours, especially after thumb dragging.
        const auto visibleLastPage = PageIndexForRow(ClampAnchorIndex(std::max(firstIndex, lastIndex)));
        for (int page = PageIndexForRow(anchorIndex_); page <= visibleLastPage; ++page) {
            if (activeTab_ == PopupTab::Favorites) LoadFavoritesPage(page);
            else LoadHistoryPage(page);
        }
        if (replaceCachesOnResult_ && pendingPages_.empty()) QueuePage(PageIndexForRow(anchorIndex_));
    }
    PrimePageRange(firstPage, lastPage);
}

bool MainWindowContentModel::ExecuteItemAt(const int index, const bool moveToTop, const long long now) {
    const auto item = ActivePageItemAt(index);
    if (!item.has_value()) {
        return false;
    }

    return ExecuteItem(*item, moveToTop, now);
}

bool MainWindowContentModel::ExecuteItem(const ActivePageItemMetadata& item, const bool moveToTop, const long long now) {
    bool pasted = false;
    if (item.tab == PopupTab::Favorites) {
        if (!item.favoriteId.has_value()) {
            return false;
        }
        pasted = controller_.PasteFavoriteItem(*item.favoriteId);
    } else {
        if (!item.historyId.has_value()) {
            return false;
        }
        pasted = controller_.PasteHistoryItem(*item.historyId, moveToTop, now);
    }
    if (pasted) MarkDirty();
    return pasted;
}

bool MainWindowContentModel::ExecuteHistoryItemAt(const int index, const bool moveToTop, const long long now) {
    const auto* item = HistoryItemAt(index);
    if (item == nullptr) return false;
    const bool pasted = controller_.PasteHistoryItem(item->id, moveToTop, now);
    if (pasted) MarkDirty();
    return pasted;
}

std::optional<FavoriteItem> MainWindowContentModel::UpdateFavoriteAt(
    const int index,
    const std::wstring& title,
    const std::wstring& note,
    const std::optional<std::wstring>& textContent,
    const std::optional<std::wstring>& groupName) {
    const auto* item = FavoriteItemAt(index);
    if (item == nullptr) {
        return std::nullopt;
    }

    return UpdateFavoriteById(item->id, title, note, textContent, groupName);
}

std::optional<FavoriteItem> MainWindowContentModel::UpdateFavoriteById(
    std::wstring id, const std::wstring& title, const std::wstring& note,
    const std::optional<std::wstring>& textContent, const std::optional<std::wstring>& groupName) {
    auto updated = controller_.UpdateFavoriteTitleAndNote(id, title, note, textContent, groupName);
    if (updated.has_value()) {
        Refresh();
    }

    return updated;
}

bool MainWindowContentModel::DeleteHistoryAt(const int index) {
    const auto* item = HistoryItemAt(index);
    if (item == nullptr) {
        return false;
    }

    const auto deleted = controller_.DeleteHistoryItem(item->id);
    if (deleted) {
        Refresh();
    }
    return deleted;
}

bool MainWindowContentModel::SetFavoritePinned(const std::wstring& id, const bool pinned) {
    if (!controller_.SetFavoritePinned(id, pinned)) return false;
    Refresh();
    return true;
}

bool MainWindowContentModel::DeleteFavoriteAt(const int index) {
    const auto* item = FavoriteItemAt(index);
    if (item == nullptr) {
        return false;
    }

    const auto deleted = controller_.DeleteFavoriteItem(item->id);
    if (deleted) {
        Refresh();
    }
    return deleted;
}

std::optional<FavoriteToggleResult> MainWindowContentModel::ToggleFavoriteFromHistoryAt(
    const int index,
    const long long now) {
    const auto* item = HistoryItemAt(index);
    if (item == nullptr) {
        return std::nullopt;
    }

    auto result = controller_.ToggleFavoriteFromHistory(item->id, now);
    Refresh();
    return result;
}

std::optional<HistoryItem> MainWindowContentModel::TogglePinnedHistoryAt(const int index, const long long now) {
    const auto* item = HistoryItemAt(index);
    if (item == nullptr) {
        return std::nullopt;
    }

    auto updated = controller_.TogglePinnedHistoryItem(item->id, now);
    if (updated.has_value()) {
        if (async_) restoreHistoryId_ = updated->id;
        Refresh();
    }

    return updated;
}

void MainWindowContentModel::FailHistorySelectionRestore() {
    failedRestoreHistoryId_ = std::exchange(restoreHistoryId_, std::nullopt);
    restoredHistoryIndex_.reset();
    BeginAsyncGeneration();
    // Row indexes are no longer trustworthy; expose no rows until retry or navigation.
    ResetCaches();
    replaceCachesOnResult_ = false;
    ClearTextPreview();
    lastError_ = UiText(L"Unable to restore the selected item.", L"无法恢复所选项目。");
}

void MainWindowContentModel::Refresh() {
    ClearTextPreview();
    if (async_ && !visible_) {
        dirty_ = true;
        return;
    }
    dirty_ = false;
    if (!restoreHistoryId_) restoreHistoryId_ = failedRestoreHistoryId_;
    failedRestoreHistoryId_.reset();
    if (!async_) lastError_.clear();
    BeginAsyncGeneration();
    replaceCachesOnResult_ = async_ != nullptr;
    if (!async_ && restoreHistoryId_) {
        try {
            const auto index = controller_.FindHistoryItemIndex(
                *restoreHistoryId_, request_, activeTab_ == PopupTab::Images);
            if (!index) throw std::runtime_error("History selection no longer exists");
            anchorIndex_ = *index;
            RefreshWindowAroundAnchor();
            const auto* selected = HistoryItemAt(*index);
            if (!selected || selected->id != *restoreHistoryId_)
                throw std::runtime_error("History changed while restoring selection");
            restoredHistoryIndex_ = index;
            restoreHistoryId_.reset();
        } catch (...) {
            FailHistorySelectionRestore();
        }
    } else {
        RefreshWindowAroundAnchor();
    }
    NotifyRefreshObserver();
}

void MainWindowContentModel::SwitchTab(const PopupTab tab) {
    historyContextReturn_.reset();
    contextAnchorId_.reset();
    request_.historySortMode = HistorySortMode::ListOrder;
    restoreHistoryId_.reset();
    failedRestoreHistoryId_.reset();
    restoredHistoryIndex_.reset();
    activeTab_ = tab;
    anchorIndex_ = 0;
    request_.offset = 0;
    ResetCaches();
    Refresh();
}

void MainWindowContentModel::SetSearch(std::wstring value) {
    historyContextReturn_.reset();
    contextAnchorId_.reset();
    request_.historySortMode = HistorySortMode::ListOrder;
    restoreHistoryId_.reset();
    failedRestoreHistoryId_.reset();
    restoredHistoryIndex_.reset();
    request_.query = std::move(value);
    request_.offset = 0;
    anchorIndex_ = 0;
    ResetCaches();
    if (async_ && visible_) {
        if (auto prime = async_->pendingPrime.lock()) prime->SetSuccessor(request_.query);
    }
    Refresh();
}

bool MainWindowContentModel::InHistoryContext() const noexcept {
    return historyContextReturn_.has_value();
}

bool MainWindowContentModel::ShowHistoryContext(const int index, const HistorySortMode sortMode) {
    if (sortMode == HistorySortMode::ListOrder || restoreHistoryId_) return false;
    const auto item = ActivePageItemAt(index);
    if (!item || !item->historyId) return false;
    if (!historyContextReturn_) {
        historyContextReturn_ = HistoryContextReturn{activeTab_, request_, *item->historyId};
    }
    activeTab_ = PopupTab::History;
    request_.query.clear();
    request_.offset = 0;
    request_.historySortMode = sortMode;
    anchorIndex_ = 0;
    contextAnchorId_ = item->historyId;
    restoreHistoryId_ = item->historyId;
    restoredHistoryIndex_.reset();
    ResetCaches();
    Refresh();
    return true;
}

bool MainWindowContentModel::ReturnFromHistoryContext() {
    if (!historyContextReturn_) return false;
    const auto saved = *historyContextReturn_;
    historyContextReturn_.reset();
    contextAnchorId_.reset();
    activeTab_ = saved.tab;
    request_ = saved.request;
    anchorIndex_ = 0;
    restoreHistoryId_ = saved.historyId;
    restoredHistoryIndex_.reset();
    ResetCaches();
    Refresh();
    return true;
}

void MainWindowContentModel::SetFavoriteGroupFilter(std::wstring value) {
    if (request_.groupFilter == value) {
        return;
    }

    request_.groupFilter = std::move(value);
    request_.offset = 0;
    anchorIndex_ = 0;
    favoritesCache_ = {};
    if (activeTab_ == PopupTab::Favorites) {
        Refresh();
    }
}

void MainWindowContentModel::SetFavoriteSortMode(const FavoriteSortMode mode) {
    if (request_.favoriteSortMode == mode) {
        return;
    }

    request_.favoriteSortMode = mode;
    request_.offset = 0;
    anchorIndex_ = 0;
    favoritesCache_ = {};
    if (activeTab_ == PopupTab::Favorites) {
        Refresh();
    }
}

void MainWindowContentModel::ToggleFavoriteSortMode() {
    SetFavoriteSortMode(
        request_.favoriteSortMode == FavoriteSortMode::RecentUpdated
            ? FavoriteSortMode::RecentlyUsed
            : FavoriteSortMode::RecentUpdated);
}

void MainWindowContentModel::SetRefreshObserver(RefreshObserver observer, RefreshObserver previewOnly,
                                                PageObserver addedPage) {
    refreshObserver_ = std::move(observer);
    previewOnlyObserver_ = std::move(previewOnly);
    addedPageObserver_ = std::move(addedPage);
}

int MainWindowContentModel::EffectivePageSize() const noexcept {
    return request_.limit > 0 ? request_.limit : kDefaultPageSize;
}

int MainWindowContentModel::PageIndexForRow(const int index) const noexcept {
    if (index <= 0) {
        return 0;
    }

    return index / EffectivePageSize();
}

int MainWindowContentModel::PageOffsetForRow(const int index) const noexcept {
    return PageIndexForRow(index) * EffectivePageSize();
}

int MainWindowContentModel::ClampAnchorIndex(const int index) const noexcept {
    const auto rowCount = RowCount();
    if (rowCount <= 0) {
        return 0;
    }

    return std::clamp(index, 0, rowCount - 1);
}

void MainWindowContentModel::ResetCaches() const {
    historyCache_ = {};
    favoritesCache_ = {};
}

void MainWindowContentModel::RefreshWindowAroundAnchor() const {
    auto anchorPageIndex = PageIndexForRow(anchorIndex_);
    if (async_) {
        SetAsyncPageRange(anchorPageIndex, anchorPageIndex);
        QueuePage(anchorPageIndex);
        return;
    }
    ResetCaches();
    if (activeTab_ == PopupTab::Favorites) {
        LoadFavoritesPage(anchorPageIndex);
        if (favoritesCache_.totalCount > 0 && anchorIndex_ >= favoritesCache_.totalCount) {
            anchorIndex_ = favoritesCache_.totalCount - 1;
            anchorPageIndex = PageIndexForRow(anchorIndex_);
            LoadFavoritesPage(anchorPageIndex);
        }
        favoritesCache_.Trim(
            std::max(0, anchorPageIndex - kDefaultPrefetchPageCount),
            anchorPageIndex + kDefaultPrefetchPageCount);
        return;
    }

    LoadHistoryPage(anchorPageIndex);
    if (historyCache_.totalCount > 0 && anchorIndex_ >= historyCache_.totalCount) {
        anchorIndex_ = historyCache_.totalCount - 1;
        anchorPageIndex = PageIndexForRow(anchorIndex_);
        LoadHistoryPage(anchorPageIndex);
    }
    historyCache_.Trim(
        std::max(0, anchorPageIndex - kDefaultPrefetchPageCount),
        anchorPageIndex + kDefaultPrefetchPageCount);
}

void MainWindowContentModel::PrimePageRange(const int firstPageIndex, const int lastPageIndex) const {
    for (int pageIndex = firstPageIndex; pageIndex <= lastPageIndex; ++pageIndex) {
        if (activeTab_ == PopupTab::Favorites) {
            LoadFavoritesPage(pageIndex);
        } else {
            LoadHistoryPage(pageIndex);
        }
    }

    if (activeTab_ == PopupTab::Favorites) {
        favoritesCache_.Trim(firstPageIndex, lastPageIndex);
    } else {
        historyCache_.Trim(firstPageIndex, lastPageIndex);
    }
}

void MainWindowContentModel::LoadHistoryPage(const int pageIndex) const {
    if (pageIndex < 0 || historyCache_.pages.find(pageIndex) != historyCache_.pages.end()) {
        return;
    }

    if (historyCache_.countKnown && pageIndex * EffectivePageSize() >= historyCache_.totalCount) return;
    if (async_) { QueuePage(pageIndex); return; }

    auto request = request_;
    request.offset = pageIndex * EffectivePageSize();
    request.limit = EffectivePageSize();
    historyCache_.Adopt(pageIndex, activeTab_ == PopupTab::Images
        ? controller_.LoadImagePage(request)
        : controller_.LoadHistoryPage(request));
    const auto& page = HistoryPage();
    historyCache_.totalCount = std::max(page.totalCount,
        page.items.empty() ? 0 : page.request.offset + static_cast<int>(page.items.size()));
}

void MainWindowContentModel::LoadFavoritesPage(const int pageIndex) const {
    if (pageIndex < 0 || favoritesCache_.pages.find(pageIndex) != favoritesCache_.pages.end()) {
        return;
    }

    if (favoritesCache_.countKnown && pageIndex * EffectivePageSize() >= favoritesCache_.totalCount) return;
    if (async_) { QueuePage(pageIndex); return; }

    auto request = request_;
    request.offset = pageIndex * EffectivePageSize();
    request.limit = EffectivePageSize();
    favoritesCache_.Adopt(pageIndex, controller_.LoadFavoritesPage(request));
    const auto& page = FavoritesPage();
    favoritesCache_.totalCount = std::max(page.totalCount,
        page.items.empty() ? 0 : page.request.offset + static_cast<int>(page.items.size()));
}

const HistoryItem* MainWindowContentModel::HistoryItemAt(const int index) const {
    if (activeTab_ == PopupTab::Favorites || index < 0 || index >= RowCount()) {
        return nullptr;
    }

    const auto pageIndex = PageIndexForRow(index);
    LoadHistoryPage(pageIndex);
    return historyCache_.ItemAt(pageIndex, index - PageOffsetForRow(index));
}

const FavoriteItem* MainWindowContentModel::FavoriteItemAt(const int index) const {
    if (activeTab_ != PopupTab::Favorites || index < 0 || index >= RowCount()) {
        return nullptr;
    }

    const auto pageIndex = PageIndexForRow(index);
    LoadFavoritesPage(pageIndex);
    return favoritesCache_.ItemAt(pageIndex, index - PageOffsetForRow(index));
}

void MainWindowContentModel::NotifyRefreshObserver() const {
    if (refreshObserver_) {
        refreshObserver_();
    }
}

}  // namespace winclipboardx
