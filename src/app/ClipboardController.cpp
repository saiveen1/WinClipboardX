#include "app/ClipboardController.h"

#include "core/PasteService.h"
#include "storage/FavoritesRepository.h"
#include "storage/HistoryRepository.h"

#include <chrono>
#include <stdexcept>
#include <utility>

namespace winclipboardx {

namespace {

std::wstring FavoriteIdForHistoryItem(const long long historyId) {
    return L"history-" + std::to_wstring(historyId);
}

long long CurrentUnixTimestampMillis() {
    const auto now = std::chrono::system_clock::now().time_since_epoch();
    return std::chrono::duration_cast<std::chrono::milliseconds>(now).count();
}

}  // namespace

std::optional<std::wstring> ClipboardPageLoader::LoadPreviewText(const long long id) const {
    auto item = GetHistoryItemById(id);
    if (!item || item->kind != ItemKind::Text) return std::nullopt;
    return std::move(item->textContent);
}

std::shared_ptr<const std::wstring> ClipboardPageLoader::LoadSharedHistoryPreviewText(const long long id) const {
    auto text = LoadPreviewText(id);
    return text ? std::make_shared<const std::wstring>(std::move(*text)) : nullptr;
}

std::optional<std::wstring> ClipboardPageLoader::LoadPreviewText(const std::wstring& favoriteId) const {
    auto item = GetFavoriteItemById(favoriteId);
    if (!item || item->kind != ItemKind::Text) return std::nullopt;
    return std::move(item->textContent);
}

ClipboardController::ClipboardController(
    HistoryRepository& history,
    FavoritesRepository& favorites,
    PasteService& pasteService)
    : history_(history),
      favorites_(favorites),
      pasteService_(pasteService) {}

HistoryPageResult ClipboardController::LoadHistoryPage(const ClipboardPageRequest& request) const {
    HistoryPageResult result;
    result.request = request;
    auto page = history_.ListPage(request.offset, request.limit, request.query, std::nullopt, 0,
                                  request.historySortMode);
    result.totalCount = page.totalCount;
    result.items = std::move(page.items);
    return result;
}

HistoryPageResult ClipboardController::LoadImagePage(const ClipboardPageRequest& request) const {
    HistoryPageResult result;
    result.request = request;
    auto page = history_.ListPage(request.offset, request.limit, request.query, ItemKind::Image, 0,
                                  request.historySortMode);
    result.totalCount = page.totalCount;
    result.items = std::move(page.items);
    return result;
}

std::optional<int> ClipboardController::FindHistoryItemIndex(
    const long long id, const ClipboardPageRequest& request, const bool imagesOnly) const {
    return history_.FindIndex(id, request.query,
        imagesOnly ? std::optional<ItemKind>(ItemKind::Image) : std::nullopt, request.historySortMode);
}

FavoritesPageResult ClipboardController::LoadFavoritesPage(const ClipboardPageRequest& request) const {
    FavoritesPageResult result;
    result.request = request;
    auto page = favorites_.SearchPage(
        request.offset,
        request.limit,
        request.query,
        request.groupFilter,
        request.favoriteSortMode);
    result.totalCount = page.totalCount;
    result.items = std::move(page.items);
    result.availableGroups = std::move(page.groupNames);
    return result;
}

std::optional<HistoryItem> ClipboardController::GetHistoryItemById(const long long id) const {
    return history_.GetById(id);
}

std::optional<FavoriteItem> ClipboardController::GetFavoriteItemById(const std::wstring& id) const {
    return favorites_.GetById(id);
}

bool ClipboardController::DeleteHistoryItem(const long long historyId) {
    return history_.DeleteById(historyId);
}

bool ClipboardController::PasteHistoryItem(const long long id, const bool moveToTop, const long long now) {
    return pasteService_.PasteHistoryItem(id, moveToTop, now);
}

bool ClipboardController::PasteFavoriteItem(const std::wstring& favoriteId) {
    auto favorite = favorites_.GetForPaste(favoriteId);
    if (!favorite.has_value()) {
        return false;
    }

    const auto pastedId = std::move(favorite->id);
    if (!pasteService_.PasteFavoriteItem(std::move(*favorite))) {
        return false;
    }

    try {
        favorites_.IncrementPasteCount(pastedId, CurrentUnixTimestampMillis());
    } catch (const std::runtime_error&) {
        // Paste was sent; drop this statistics update without retrying either operation.
        ::OutputDebugStringW(L"WinClipboardX: favorite paste statistics update failed.\n");
    }
    return true;
}

bool ClipboardController::DeleteFavoriteItem(const std::wstring& favoriteId) {
    return favorites_.DeleteById(favoriteId);
}

FavoriteToggleResult ClipboardController::ToggleFavoriteFromHistory(const long long historyId, const long long now) {
    favorites_.ToggleFromHistory(history_, historyId, now);

    FavoriteToggleResult result;
    result.favorite = favorites_.GetBySourceHistoryId(historyId);
    result.isFavorite = result.favorite.has_value();
    return result;
}

std::optional<HistoryItem> ClipboardController::TogglePinnedHistoryItem(const long long historyId, const long long now) {
    return history_.TogglePinned(historyId, now);
}

bool ClipboardController::SetFavoritePinned(const std::wstring& favoriteId, const bool pinned) {
    return favorites_.SetPinned(favoriteId, pinned);
}

std::optional<FavoriteItem> ClipboardController::UpdateFavoriteTitleAndNote(
    const std::wstring& favoriteId,
    const std::wstring& title,
    const std::wstring& note,
    const std::optional<std::wstring>& textContent,
    const std::optional<std::wstring>& groupName) {
    if (!favorites_.UpdateTitleAndNote(favoriteId, title, note, textContent, groupName)) {
        return std::nullopt;
    }
    return favorites_.GetById(favoriteId);
}

}  // namespace winclipboardx
