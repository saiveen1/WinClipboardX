#include <doctest/doctest.h>

#include "core/Models.h"
#include "storage/Database.h"
#include "storage/FavoritesRepository.h"
#include "storage/HistoryRepository.h"

#include <vector>

TEST_CASE("history repository pages newest text items first") {
    auto db = winclipboardx::Database::OpenInMemory();
    winclipboardx::HistoryRepository history(*db);

    history.InsertText(L"alpha", L"alpha", false, 100);
    history.InsertText(L"beta", L"beta", false, 200);

    const auto page = history.ListPage(0, 10, L"");
    REQUIRE(page.size() == 2);
    CHECK(page[0].textContent == L"beta");
    CHECK(page[0].kind == winclipboardx::ItemKind::Text);
    CHECK(page[1].textContent == L"alpha");
}

TEST_CASE("history repository keeps pinned rows ahead of unpinned rows") {
    auto db = winclipboardx::Database::OpenInMemory();
    winclipboardx::HistoryRepository history(*db);

    history.InsertText(L"unpinned-newer", L"unpinned-newer", false, 300);
    history.InsertText(L"pinned-older", L"pinned-older", true, 100);
    history.InsertText(L"pinned-newer", L"pinned-newer", true, 200);

    const auto page = history.ListPage(0, 10, L"");
    REQUIRE(page.size() == 3);
    CHECK(page[0].textContent == L"pinned-newer");
    CHECK(page[1].textContent == L"pinned-older");
    CHECK(page[2].textContent == L"unpinned-newer");
}

TEST_CASE("history repository search filters text content") {
    auto db = winclipboardx::Database::OpenInMemory();
    winclipboardx::HistoryRepository history(*db);

    history.InsertText(L"Alpha note", L"alpha note", false, 100);
    history.InsertText(L"Beta entry", L"beta entry", false, 200);

    const auto page = history.ListPage(0, 10, L"beta");
    REQUIRE(page.size() == 1);
    CHECK(page[0].textContent == L"Beta entry");
}

TEST_CASE("history repository search supports mixed CJK and symbol-aware tokens") {
    auto db = winclipboardx::Database::OpenInMemory();
    winclipboardx::HistoryRepository history(*db);

    history.InsertText(L"C++ 编程 foo_bar 指南", L"cpp-guide", false, 100);

    const auto cppPage = history.ListPage(0, 10, L"C++");
    const auto cjkPage = history.ListPage(0, 10, L"编程");
    const auto symbolPage = history.ListPage(0, 10, L"foo_bar");

    REQUIRE(cppPage.size() == 1);
    CHECK(cppPage[0].textContent == L"C++ 编程 foo_bar 指南");
    REQUIRE(cjkPage.size() == 1);
    CHECK(cjkPage[0].textContent == L"C++ 编程 foo_bar 指南");
    REQUIRE(symbolPage.size() == 1);
    CHECK(symbolPage[0].textContent == L"C++ 编程 foo_bar 指南");
}

TEST_CASE("history repository search matches image paths for image rows") {
    auto db = winclipboardx::Database::OpenInMemory();
    winclipboardx::HistoryRepository history(*db);

    history.InsertImage(L"images\\original\\cat-snapshot.png", L"images\\thumbs\\cat-snapshot.png", L"image:cat", false, 100);
    history.InsertText(L"Beta entry", L"beta entry", false, 200);

    const auto page = history.ListPage(0, 10, L"snapshot");
    REQUIRE(page.size() == 1);
    CHECK(page[0].kind == winclipboardx::ItemKind::Image);
    CHECK(page[0].imageRelPath == L"images\\original\\cat-snapshot.png");
}

TEST_CASE("favorites repository searches title and note") {
    auto db = winclipboardx::Database::OpenInMemory();
    winclipboardx::FavoritesRepository favorites(*db);

    favorites.InsertText(L"fav-1", L"常用地址", L"发货地址", L"上海市徐汇区", L"全部", 100);
    favorites.InsertText(L"fav-2", L"登录码", L"银行验证码", L"123456", L"全部", 200);

    const auto noteResult = favorites.SearchPage(0, 10, L"银行");
    REQUIRE(noteResult.size() == 1);
    CHECK(noteResult[0].title == L"登录码");

    const auto titleResult = favorites.SearchPage(0, 10, L"常用");
    REQUIRE(titleResult.size() == 1);
    CHECK(titleResult[0].note == L"发货地址");
}

TEST_CASE("favorites repository pages newest text items first") {
    auto db = winclipboardx::Database::OpenInMemory();
    winclipboardx::FavoritesRepository favorites(*db);

    favorites.InsertText(L"fav-1", L"First", L"", L"alpha", L"全部", 100);
    favorites.InsertText(L"fav-2", L"Second", L"", L"beta", L"全部", 200);

    const auto page = favorites.SearchPage(0, 10, L"");
    REQUIRE(page.size() == 2);
    CHECK(page[0].id == L"fav-2");
    CHECK(page[0].kind == winclipboardx::ItemKind::Text);
    CHECK(page[1].id == L"fav-1");
}

TEST_CASE("favorites repository search matches image paths for image favorites") {
    auto db = winclipboardx::Database::OpenInMemory();
    winclipboardx::HistoryRepository history(*db);
    winclipboardx::FavoritesRepository favorites(*db);

    const auto historyId = history.InsertImage(
        L"images\\original\\dog-shot.png",
        L"images\\thumbs\\dog-shot.png",
        L"image:dog",
        false,
        100);
    favorites.ToggleFromHistory(history, historyId, 200);

    const auto page = favorites.SearchPage(0, 10, L"dog-shot");
    REQUIRE(page.size() == 1);
    CHECK(page[0].kind == winclipboardx::ItemKind::Image);
    CHECK(page[0].imageRelPath == L"images\\original\\dog-shot.png");
}

TEST_CASE("px1593 favorites filter literal group names and sort by use count before recency") {
    auto db = winclipboardx::Database::OpenInMemory();
    winclipboardx::FavoritesRepository favorites(*db);

    favorites.InsertText(L"fav-1", L"Alpha", L"", L"one", L"All", 100);
    favorites.InsertText(L"fav-2", L"Beta", L"", L"two", L"全部", 200);
    favorites.IncrementPasteCount(L"fav-1", 300);
    favorites.IncrementPasteCount(L"fav-1", 400);
    favorites.IncrementPasteCount(L"fav-2", 500);

    const auto filtered = favorites.SearchPage(0, 10, L"", L"All");
    REQUIRE(filtered.size() == 1);
    CHECK(filtered[0].id == L"fav-1");
    CHECK(filtered.groupNames == std::vector<std::wstring>{L"All", L"全部"});
    const auto otherGroup = favorites.SearchPage(0, 10, L"", L"全部");
    REQUIRE(otherGroup.size() == 1);
    CHECK(otherGroup[0].id == L"fav-2");

    const auto sorted = favorites.SearchPage(
        0,
        10,
        L"",
        L"",
        winclipboardx::FavoriteSortMode::RecentlyUsed);
    REQUIRE(sorted.size() == 2);
    CHECK(sorted[0].id == L"fav-1");
    CHECK(sorted[1].id == L"fav-2");
}
