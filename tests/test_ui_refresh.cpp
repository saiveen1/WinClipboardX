#include <doctest/doctest.h>

#include "ui/MainWindow.h"
#include "ui/UiLanguage.h"
#include "ui_capture.h"

namespace {
using namespace winclipboardx;

struct LanguageRestore {
    std::wstring previous = UiText(L"en", L"zh-CN");
    ~LanguageRestore() { SetUiLanguage(previous); }
};

class PreviewLoader final : public ClipboardPageLoader {
public:
    mutable int loads = 0;
    HistoryPageResult LoadHistoryPage(const ClipboardPageRequest& request) const override {
        ++loads;
        HistoryPageResult page;
        page.request = request;
        if (!request.query.empty()) return page;
        const wchar_t* samples[] = {
            L"Good ideas deserve a second copy.", L"把常用的文字，放在随手可及的地方。",
            L"Design review · Monday, 10:30", L"Remember to bring the latest mockups.",
            L"会议纪要：优先保证流畅，再打磨细节。", L"Hello, clipboard. 你好，剪贴板。"};
        page.totalCount = 6;
        for (int index = 0; index < 6; ++index) {
            HistoryItem item;
            item.id = index + 1;
            item.textContent = samples[index];
            item.sourceApp = index % 2 ? L"Notes" : L"Browser";
            page.items.push_back(std::move(item));
        }
        return page;
    }
    HistoryPageResult LoadImagePage(const ClipboardPageRequest& request) const override {
        return LoadHistoryPage(request);
    }
    FavoritesPageResult LoadFavoritesPage(const ClipboardPageRequest& request) const override {
        ++loads;
        FavoritesPageResult page;
        page.request = request;
        page.totalCount = 3;
        const wchar_t* titles[] = {L"Quick introduction / 自我介绍", L"Meeting notes / 会议纪要", L"A useful reminder / 备忘"};
        for (int index = 0; index < 3; ++index) {
            FavoriteItem item;
            item.id = std::to_wstring(index);
            item.title = titles[index];
            item.note = L"Saved for later · 常用内容，随时取用";
            item.textContent = L"Synthetic clipboard content for visual review.";
            page.items.push_back(std::move(item));
        }
        return page;
    }
    bool PasteHistoryItem(long long, bool, long long) override { return false; }
    FavoriteToggleResult ToggleFavoriteFromHistory(long long, long long) override { return {}; }
};
}  // namespace

TEST_CASE("language refresh keeps the native selection and query without reloading history") {
    LanguageRestore restore;
    SetUiLanguage(L"en");
    PreviewLoader loader;
    MainWindowContentModel model(loader, ClipboardPageRequest{0, 50});
    MainWindow window;
    window.SetImagePreviewEnabled(false);
    REQUIRE(window.Create(::GetModuleHandleW(nullptr)));
    window.AttachContentModel(&model);
    window.SetSelectedIndex(2);
    const auto loads = loader.loads;
    const auto edit = ::GetDlgItem(window.Handle(), 1001);
    REQUIRE(edit != nullptr);
    for (const auto* language : {L"en", L"zh-CN"}) {
        SetUiLanguage(language);
        window.RefreshLanguage();
        wchar_t cue[64]{};
        REQUIRE(::SendMessageW(edit, EM_GETCUEBANNER, reinterpret_cast<WPARAM>(cue), 64));
        CHECK(std::wstring(cue) == UiText(L"Search clipboard…", L"搜索剪贴板…"));
        CHECK(window.State().SelectedIndex() == 2);
        CHECK(window.State().Search().empty());
        CHECK(loader.loads == loads);
        CHECK_FALSE(::IsWindowVisible(window.Handle()));
    }
    window.AttachContentModel(nullptr);
}

TEST_CASE("native bilingual clipboard layouts render with synthetic content") {
    LanguageRestore restore;
    PreviewLoader loader;
    MainWindowContentModel model(loader, ClipboardPageRequest{0, 50});
    MainWindow window;
    window.SetImagePreviewEnabled(false);
    REQUIRE(window.Create(::GetModuleHandleW(nullptr)));
    window.AttachContentModel(&model);
    for (const auto* language : {L"en", L"zh-CN"}) {
        SetUiLanguage(language);
        window.RefreshLanguage();
        window.SwitchTab(PopupTab::History);
        window.SetSearch(L"");
        CHECK(test::CaptureUiWindow(window.Handle(), (std::wstring(L"main-") + language + L".bmp").c_str()));
        window.SwitchTab(PopupTab::Favorites);
        window.SetListPresentation(true, true);
        CHECK(test::CaptureUiWindow(window.Handle(), (std::wstring(L"favorites-") + language + L".bmp").c_str()));
        window.SwitchTab(PopupTab::History);
        window.SetSearch(L"missing");
        CHECK(test::CaptureUiWindow(window.Handle(), (std::wstring(L"empty-") + language + L".bmp").c_str()));
    }
    CHECK_FALSE(::IsWindowVisible(window.Handle()));
    window.AttachContentModel(nullptr);
}
