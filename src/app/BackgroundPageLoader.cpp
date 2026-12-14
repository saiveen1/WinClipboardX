#include "app/BackgroundPageLoader.h"
#include "storage/Database.h"
#include "storage/HistoryRepository.h"
#include "storage/FavoritesRepository.h"
#include "storage/HistoryBodySql.h"
#include "storage/SearchCandidates.h"

namespace winclipboardx {
namespace {
std::optional<std::wstring> ReadPreviewText(Database::Statement& statement) {
    if (!statement.Step() || ItemKindFromStorage(statement.ColumnText(0)) != ItemKind::Text)
        return std::nullopt;
    return statement.ColumnText(1);
}

class BackgroundPageLoader final : public ClipboardPageLoader {
public:
    explicit BackgroundPageLoader(std::unique_ptr<Database> database, HistoryPageTimings* timings = nullptr)
        : database_(std::move(database)), history_(*database_, timings), favorites_(*database_) {}

    void SetCancellationCheck(std::function<bool()> check) override {
        database_->SetCancellationCheck(std::move(check));
    }
    std::optional<int> FindHistoryItemIndex(long long id, const ClipboardPageRequest& request,
                                          bool imagesOnly) const override {
        return history_.FindIndex(id, request.query,
            imagesOnly ? std::optional<ItemKind>(ItemKind::Image) : std::nullopt, request.historySortMode);
    }
    HistoryPageResult LoadHistoryPage(const ClipboardPageRequest& request) const override {
        return LoadHistory(request, std::nullopt);
    }
    HistoryPageResult LoadImagePage(const ClipboardPageRequest& request) const override {
        return LoadHistory(request, ItemKind::Image);
    }
    FavoritesPageResult LoadFavoritesPage(const ClipboardPageRequest& request) const override {
        auto page = favorites_.SearchPage(request.offset, request.limit, request.query,
            request.groupFilter, request.favoriteSortMode, 512);
        return {request, page.totalCount, std::move(page.items), std::move(page.groupNames)};
    }
    std::optional<HistoryItem> GetHistoryItemById(long long id) const override { return history_.GetById(id); }
    std::optional<FavoriteItem> GetFavoriteItemById(const std::wstring& id) const override {
        return favorites_.GetById(id);
    }
    std::optional<std::wstring> LoadPreviewText(long long id) const override {
        return history_.ReadPreviewText(id);
    }
    std::shared_ptr<const std::wstring> LoadSharedHistoryPreviewText(long long id) const override {
        return history_.LoadSharedPreviewText(id);
    }
    std::optional<std::wstring> LoadPreviewText(const std::wstring& favoriteId) const override {
        const auto snapshot = PinPageSnapshot(*database_);
        auto statement = database_->Prepare(
            L"SELECT item_kind, " + ProjectBodySql(HasPackedBodies(*database_), BodyStore::Favorite, 0) +
            L" FROM favorites WHERE id = ?");
        statement.Bind(1, favoriteId);
        return ReadPreviewText(statement);
    }
    bool PasteHistoryItem(long long, bool, long long) override { return false; }
    FavoriteToggleResult ToggleFavoriteFromHistory(long long, long long) override { return {}; }
private:
    HistoryPageResult LoadHistory(const ClipboardPageRequest& request, std::optional<ItemKind> kind) const {
        auto page = history_.ListPage(request.offset, request.limit, request.query, kind, 512,
                                      request.historySortMode, request.primeHistoryRows, request.primeHandoff.get());
        return {request, page.totalCount, std::move(page.items), std::move(page.listIdentity)};
    }
    std::unique_ptr<Database> database_;
    HistoryRepository history_;
    FavoritesRepository favorites_;
};
}  // namespace

std::unique_ptr<ClipboardPageLoader> CreateBackgroundPageLoader(const std::wstring& databasePath) {
    return std::make_unique<BackgroundPageLoader>(Database::OpenFile(databasePath, {DatabaseOpenMode::ReadOnly, false}));
}

std::unique_ptr<ClipboardPageLoader> CreateInspectionPageLoader(const std::wstring& databasePath,
                                                              HistoryPageTimings* timings) {
    return std::make_unique<BackgroundPageLoader>(Database::OpenForInspection(databasePath), timings);
}
}  // namespace winclipboardx
