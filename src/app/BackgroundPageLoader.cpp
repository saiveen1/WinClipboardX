#include "app/BackgroundPageLoader.h"
#include "storage/BodyCodec.h"
#include "storage/Database.h"
#include "storage/HistoryRepository.h"
#include "storage/FavoritesRepository.h"
#include "storage/HistoryBodySql.h"
#include "storage/SearchCandidates.h"

#include <stdexcept>

namespace winclipboardx {
namespace {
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
        auto& db = *database_;
        const auto snapshot = PinPageSnapshot(db);
        const auto check = [&] {
            if (db.IsCancellationRequested()) throw std::runtime_error("Favorite preview read cancelled");
        };
        check();
        // Share the paste decoder without loading the ID, paths or display fields.
        const bool packed = HasPackedBodies(db);
        auto row = db.Prepare(L"SELECT item_kind, " + StoredBodySql(packed, BodyStore::Favorite) +
            (packed ? L", text_z IS NULL" : L"") + L" FROM favorites WHERE id = ?");
        row.Bind(1, favoriteId);
        if (!row.Step()) return std::nullopt;
        const bool text = ItemKindFromStorage(row.ColumnText(0)) == ItemKind::Text;
        const bool frame = packed && !row.ColumnInt(2);
        if (!text && !frame) return std::nullopt;
        // The old SELECT also rejected corrupt frames on anomalous image rows.
        check();
        auto body = frame ? DecodeStoredBody(db, row.ColumnBlob(1)) : row.ColumnText(1);
        check();
        if (!text) return std::nullopt;
        return body;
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
