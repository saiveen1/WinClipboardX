#include <doctest/doctest.h>

#include "app/DataMaintenance.h"
#include "storage/DataMaintenance.h"
#include "storage/Database.h"
#include "storage/FavoritesRepository.h"
#include "storage/HistoryRepository.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <system_error>

namespace {

class ScopedTempDir {
public:
    explicit ScopedTempDir(const char* name)
        : path_(CreateUniquePath(name)) {
        std::filesystem::create_directories(path_);
    }

    ~ScopedTempDir() {
        std::error_code error;
        std::filesystem::remove_all(path_, error);
    }

    const std::filesystem::path& Path() const noexcept {
        return path_;
    }

private:
    static std::filesystem::path CreateUniquePath(const char* name) {
        const auto base = std::filesystem::temp_directory_path() / "winclipboardx-tests" / name;
        std::filesystem::create_directories(base);
        const auto seed = static_cast<unsigned long long>(
            std::chrono::steady_clock::now().time_since_epoch().count());
        for (unsigned long long attempt = 0; attempt < 256; ++attempt) {
            const auto candidate = base / ("case-" + std::to_string(seed + attempt));
            if (!std::filesystem::exists(candidate)) {
                return candidate;
            }
        }

        throw std::runtime_error("Failed to allocate temporary directory");
    }

    std::filesystem::path path_;
};

void WriteTextFile(const std::filesystem::path& path, const char* bytes = "png") {
    std::filesystem::create_directories(path.parent_path());
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    stream << bytes;
}

}  // namespace

TEST_CASE("data maintenance exports the current database into a chosen directory") {
    auto database = winclipboardx::Database::OpenInMemory();
    winclipboardx::HistoryRepository history(*database);
    history.InsertText(L"alpha", L"alpha", false, 100);

    ScopedTempDir exportDir("data-maintenance-export");
    winclipboardx::DataMaintenanceService service(*database);

    const auto result = service.ExportDatabase(exportDir.Path().wstring());

    CHECK(result.success == true);
    CHECK_FALSE(result.exportedPath.empty());
    CHECK(std::filesystem::exists(result.exportedPath));

    auto exportedDatabase = winclipboardx::Database::OpenFile(
        result.exportedPath,
        winclipboardx::DatabaseOpenOptions{winclipboardx::DatabaseOpenMode::ReadOnly, false});
    winclipboardx::HistoryRepository exportedHistory(*exportedDatabase);
    const auto page = exportedHistory.ListPage(0, 10, L"alpha");
    REQUIRE(page.size() == 1);
    CHECK(page[0].textContent == L"alpha");
}

TEST_CASE("image cleanup preserves absolute and cross-column references") {
    auto database = winclipboardx::Database::OpenInMemory();
    winclipboardx::HistoryRepository history(*database);
    ScopedTempDir directory("data-maintenance-absolute");
    const auto original = directory.Path() / "images" / "original" / "Absolute.png";
    const auto aliased = directory.Path() / "images" / "original" / "thumbnail-alias.png";
    const auto orphan = directory.Path() / "images" / "original" / "orphan.png";
    WriteTextFile(original); WriteTextFile(aliased); WriteTextFile(orphan);
    history.InsertImage(original.wstring(), aliased.wstring(), L"image", false, 100);
    const auto result = winclipboardx::DataMaintenanceService(*database, directory.Path().wstring()).CleanupImageArtifacts();
    REQUIRE(result.success);
    CHECK(std::filesystem::exists(original));
    CHECK(std::filesystem::exists(aliased));
    CHECK_FALSE(std::filesystem::exists(orphan));
    CHECK(result.removedOriginalFiles == 1);
}

TEST_CASE("canceled image cleanup does not remove orphan files") {
    auto database = winclipboardx::Database::OpenInMemory();
    ScopedTempDir directory("data-maintenance-canceled");
    const auto orphan = directory.Path() / "images" / "original" / "orphan.png";
    WriteTextFile(orphan);
    database->SetCancellationCheck([] { return true; });
    const auto result = winclipboardx::DataMaintenanceService(*database, directory.Path().wstring()).CleanupImageArtifacts();
    CHECK_FALSE(result.success);
    CHECK(std::filesystem::exists(orphan));
    database->SetCancellationCheck({});
}

TEST_CASE("image cleanup removes orphaned imported assets and preserves favorite references") {
    auto database = winclipboardx::Database::OpenInMemory();
    winclipboardx::HistoryRepository history(*database);
    winclipboardx::FavoritesRepository favorites(*database);
    ScopedTempDir directory("data-maintenance-import-assets");
    const auto assets = std::filesystem::path(L"imports") / L"quickclipboard" / L"assets";
    const auto kept = assets / L"kept.png";
    const auto orphan = assets / L"deleted.png";
    WriteTextFile(directory.Path() / kept);
    WriteTextFile(directory.Path() / orphan);
    const auto keptId = history.InsertImage(kept.wstring(), L"", L"kept", false, 100);
    history.InsertImage(orphan.wstring(), L"", L"deleted", false, 200);
    favorites.ToggleFromHistory(history, keptId, 300);
    winclipboardx::DataMaintenanceService maintenance(*database, directory.Path().wstring());
    REQUIRE(maintenance.ClearHistory(winclipboardx::HistoryClearScope::ImagesOnly).success);
    const auto result = maintenance.CleanupImageArtifacts();
    REQUIRE(result.success);
    CHECK(result.removedOriginalFiles == 1);
    CHECK(std::filesystem::exists(directory.Path() / kept));
    CHECK_FALSE(std::filesystem::exists(directory.Path() / orphan));
    CHECK(favorites.SearchPage(0, 10, L"").totalCount == 1);
}

TEST_CASE("data maintenance clears only the requested history scope") {
    auto database = winclipboardx::Database::OpenInMemory();
    winclipboardx::HistoryRepository history(*database);
    history.InsertText(L"alpha", L"alpha", false, 100);
    history.InsertImage(L"images\\original\\cat.png", L"images\\thumbs\\cat.png", L"image:cat", false, 200);

    winclipboardx::DataMaintenanceService service(*database);

    const auto textResult = service.ClearHistory(winclipboardx::HistoryClearScope::TextOnly);

    CHECK(textResult.success == true);
    CHECK(textResult.deletedRows == 1);
    const auto remaining = history.ListPage(0, 10, L"");
    REQUIRE(remaining.size() == 1);
    CHECK(remaining[0].kind == winclipboardx::ItemKind::Image);

    const auto imageResult = service.ClearHistory(winclipboardx::HistoryClearScope::ImagesOnly);
    CHECK(imageResult.success == true);
    CHECK(imageResult.deletedRows == 1);
    CHECK(history.ListPage(0, 10, L"").empty());
}

TEST_CASE("data maintenance removes broken image rows and orphaned image cache files") {
    ScopedTempDir storeRoot("data-maintenance-cleanup");
    auto database = winclipboardx::Database::OpenInMemory();
    winclipboardx::HistoryRepository history(*database);
    winclipboardx::FavoritesRepository favorites(*database);

    const auto keepImage = std::filesystem::path(L"images\\original\\keep.png");
    const auto keepThumb = std::filesystem::path(L"images\\thumbs\\keep.png");
    const auto missingImage = std::filesystem::path(L"images\\original\\missing.png");
    const auto missingThumb = std::filesystem::path(L"images\\thumbs\\missing.png");
    const auto orphanOriginal = storeRoot.Path() / L"images" / L"original" / L"orphan.png";
    const auto orphanThumb = storeRoot.Path() / L"images" / L"thumbs" / L"orphan.png";

    WriteTextFile(storeRoot.Path() / keepImage);
    WriteTextFile(storeRoot.Path() / keepThumb);
    WriteTextFile(orphanOriginal);
    WriteTextFile(orphanThumb);

    history.InsertImage(keepImage.wstring(), keepThumb.wstring(), L"image:keep", false, 100);
    const auto missingHistoryId = history.InsertImage(
        missingImage.wstring(),
        missingThumb.wstring(),
        L"image:missing",
        false,
        200);
    favorites.ToggleFromHistory(history, missingHistoryId, 300);

    winclipboardx::DataMaintenanceService service(*database, storeRoot.Path().wstring());
    const auto result = service.CleanupImageArtifacts();

    CHECK(result.success == true);
    CHECK(result.deletedHistoryRows == 1);
    CHECK(result.deletedFavoriteRows == 1);
    CHECK(result.removedOriginalFiles == 1);
    CHECK(result.removedThumbnailFiles == 1);
    CHECK(history.ListPage(0, 10, L"").size() == 1);
    CHECK(favorites.SearchPage(0, 10, L"").empty());
    CHECK(std::filesystem::exists(storeRoot.Path() / keepImage));
    CHECK(std::filesystem::exists(storeRoot.Path() / keepThumb));
    CHECK_FALSE(std::filesystem::exists(orphanOriginal));
    CHECK_FALSE(std::filesystem::exists(orphanThumb));
}
