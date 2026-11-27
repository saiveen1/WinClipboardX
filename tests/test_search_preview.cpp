#include <doctest/doctest.h>

#include "ui/MainWindow.h"
#include "ui/FavoriteEditDialog.h"

namespace {
using namespace winclipboardx;

class PreviewLoader final : public ClipboardPageLoader {
public:
    std::wstring originalPrefix = L"Shared document heading";
    std::wstring firstText = originalPrefix + L"\n" + std::wstring(3000, L'a') + L"\n糖果 苹果";
    std::wstring secondText = originalPrefix + L"\n" + std::wstring(3000, L'b') + L"\n糖果 葡萄";
    long long pastedHistoryId = 0;
    std::wstring pastedFavoriteId;
    std::wstring pastedText;
    std::wstring updatedText;
    bool blankPreview = false;

    HistoryPageResult LoadHistoryPage(const ClipboardPageRequest& request) const override {
        HistoryPageResult result;
        result.request = request;
        result.totalCount = 2;
        if (request.offset != 0) return result;
        HistoryItem first;
        first.id = 1;
        first.textContent = firstText;
        first.searchPreview = blankPreview ? L" \r\n\t " : L"…\r\n附近 \t 糖果\n苹果…";
        HistoryItem second;
        second.id = 2;
        second.textContent = secondText;
        second.searchPreview = blankPreview ? L" \r\n\t " : L"…\t附近　糖果\r\n葡萄…";
        result.items = {std::move(first), std::move(second)};
        return result;
    }
    HistoryPageResult LoadImagePage(const ClipboardPageRequest& request) const override { return LoadHistoryPage(request); }
    FavoritesPageResult LoadFavoritesPage(const ClipboardPageRequest& request) const override {
        FavoritesPageResult result;
        result.request = request;
        result.totalCount = 1;
        if (request.offset != 0) return result;
        FavoriteItem item;
        item.id = L"original-favorite";
        item.title = L"Saved document";
        item.textContent = firstText;
        item.note = L"Original note";
        item.searchPreview = L"…\r\n附近 \t 糖果\n苹果…";
        result.items.push_back(std::move(item));
        return result;
    }
    bool PasteHistoryItem(long long id, bool, long long) override {
        pastedHistoryId = id;
        pastedText = id == 1 ? firstText : secondText;
        return true;
    }
    bool PasteFavoriteItem(const std::wstring& id) override {
        pastedFavoriteId = id;
        pastedText = firstText;
        return true;
    }
    FavoriteToggleResult ToggleFavoriteFromHistory(long long, long long) override { return {}; }
    std::optional<FavoriteItem> UpdateFavoriteTitleAndNote(const std::wstring& id, const std::wstring& title,
        const std::wstring& note, const std::optional<std::wstring>& text,
        const std::optional<std::wstring>& group) override {
        updatedText = text.value_or(L"");
        FavoriteItem item;
        item.id = id; item.title = title; item.note = note;
        item.textContent = updatedText; item.groupName = group.value_or(L"");
        return item;
    }
};

std::wstring NativeRowText(MainWindow& window, HWND list, const int index) {
    wchar_t text[1024]{};
    NMLVDISPINFOW notification{};
    notification.hdr.hwndFrom = list;
    notification.hdr.code = LVN_GETDISPINFO;
    notification.item.mask = LVIF_TEXT;
    notification.item.iItem = index;
    notification.item.pszText = text;
    notification.item.cchTextMax = 1024;
    REQUIRE(window.HandleListDataNotification(reinterpret_cast<LPARAM>(&notification)));
    return text;
}
} // namespace

TEST_CASE("search rows show distinct deep-match context while ordinary history retains its original heading") {
    PreviewLoader loader;
    MainWindowContentModel model(loader);
    MainWindow window;
    REQUIRE(window.Create(nullptr));
    window.AttachContentModel(&model);
    REQUIRE(window.ListAdapter().Rows().size() == 2);
    CHECK(window.ListAdapter().Rows()[0].primaryText == loader.originalPrefix);
    CHECK(window.ListAdapter().Rows()[1].primaryText == loader.originalPrefix);

    window.SetSearch(L"糖果");
    REQUIRE(window.ListAdapter().Rows().size() == 2);
    CHECK(window.ListAdapter().Rows()[0].primaryText == L"… 附近 糖果 苹果…");
    CHECK(window.ListAdapter().Rows()[1].primaryText == L"… 附近 糖果 葡萄…");
    REQUIRE(model.ActivePageItemAt(1).has_value());
    CHECK(model.ActivePageItemAt(1)->textContent == loader.secondText);
    window.SetSelectedIndex(1);
    REQUIRE(window.ExecuteSelectedItem(false, 1));
    CHECK(loader.pastedHistoryId == 2);
    CHECK(loader.pastedText == loader.secondText);

    window.SetSearch(L"");
    CHECK(window.ListAdapter().Rows()[0].primaryText == loader.originalPrefix);
    CHECK(window.ListAdapter().Rows()[1].primaryText == loader.originalPrefix);
    loader.blankPreview = true;
    window.SetSearch(L"糖果");
    CHECK(window.ListAdapter().Rows()[0].primaryText == loader.originalPrefix);
}

TEST_CASE("favorite match context remains visible without details and never replaces edited or pasted content") {
    PreviewLoader loader;
    MainWindowContentModel model(loader);
    MainWindow window;
    REQUIRE(window.Create(nullptr));
    window.AttachContentModel(&model);
    window.SwitchTab(PopupTab::Favorites);
    window.SetListPresentation(true, false);
    window.SetSearch(L"糖果");
    REQUIRE(window.ListAdapter().Rows().size() == 1);
    CHECK(window.ListAdapter().Rows()[0].primaryText == L"… 附近 糖果 苹果…");
    CHECK(window.ListAdapter().Rows()[0].secondaryText == L"Saved document");
    bool presented = false;
    FavoriteEditDialog dialog([&](const FavoriteEditDialogIntent& intent, FavoriteEditDialogState&) {
        presented = true;
        CHECK(intent.initialState.title == L"Saved document");
        CHECK(intent.initialState.note == L"Original note");
        CHECK(intent.initialState.textContent == loader.firstText);
        return true;
    });
    REQUIRE(window.EditSelectedFavorite(dialog).has_value());
    CHECK(presented);
    CHECK(loader.updatedText == loader.firstText);
    REQUIRE(window.ExecuteSelectedItem(false, 1));
    CHECK(loader.pastedFavoriteId == L"original-favorite");
    CHECK(loader.pastedText == loader.firstText);
    window.SetSearch(L"");
    CHECK(window.ListAdapter().Rows()[0].primaryText == L"Saved document");
}

TEST_CASE("native virtual rows refresh their match context and restore the normal summary after clearing search") {
    PreviewLoader loader;
    MainWindowContentModel model(loader);
    MainWindow window;
    window.SetImagePreviewEnabled(false);
    REQUIRE(window.Create(::GetModuleHandleW(nullptr)));
    window.AttachContentModel(&model);
    const auto list = ::FindWindowExW(window.Handle(), nullptr, WC_LISTVIEWW, nullptr);
    REQUIRE(list != nullptr);
    window.SetSearch(L"糖果");
    CHECK(NativeRowText(window, list, 0) == L"… 附近 糖果 苹果…");
    CHECK(NativeRowText(window, list, 1) == L"… 附近 糖果 葡萄…");
    window.SetSearch(L"");
    CHECK(NativeRowText(window, list, 0) == loader.originalPrefix);
    CHECK(NativeRowText(window, list, 1) == loader.originalPrefix);
}

TEST_CASE("native virtual row text respects caller buffer bounds") {
    PreviewLoader loader;
    MainWindowContentModel model(loader);
    MainWindow window;
    window.SetImagePreviewEnabled(false);
    REQUIRE(window.Create(::GetModuleHandleW(nullptr)));
    window.AttachContentModel(&model);
    const auto list = ::FindWindowExW(window.Handle(), nullptr, WC_LISTVIEWW, nullptr);
    REQUIRE(list != nullptr);

    wchar_t text[] = {L'?', L'?', L'?', L'?', L'!'};
    NMLVDISPINFOW notification{};
    notification.hdr.hwndFrom = list;
    notification.hdr.code = LVN_GETDISPINFO;
    notification.item.mask = LVIF_TEXT;
    notification.item.iItem = 0;
    notification.item.pszText = text;
    notification.item.cchTextMax = 4;
    CHECK(window.HandleListDataNotification(reinterpret_cast<LPARAM>(&notification)));
    CHECK(std::wstring(text) == L"Sha");
    CHECK(text[4] == L'!');

    notification.item.iItem = -1;
    text[0] = L'?';
    CHECK(window.HandleListDataNotification(reinterpret_cast<LPARAM>(&notification)));
    CHECK(text[0] == L'\0');

    notification.item.iItem = 0;
    text[0] = L'?';
    notification.item.cchTextMax = 0;
    CHECK(window.HandleListDataNotification(reinterpret_cast<LPARAM>(&notification)));
    CHECK(text[0] == L'?');
    notification.item.pszText = nullptr;
    notification.item.cchTextMax = 4;
    CHECK(window.HandleListDataNotification(reinterpret_cast<LPARAM>(&notification)));
}
