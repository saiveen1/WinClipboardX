#include <doctest/doctest.h>

#include <string>
#include <vector>
#include <windows.h>
#include <commctrl.h>

#include "ui/FavoriteEditDialog.h"
#include "ui/SettingsDialog.h"
#include "ui/UiLanguage.h"
#include "ui_capture.h"

namespace {

struct DialogGeometryProbe;
thread_local DialogGeometryProbe* activeProbe = nullptr;

struct DialogGeometryProbe {
    HHOOK hook = nullptr;
    UINT_PTR timer = 0;
    HWND owner = nullptr;
    std::wstring className;
    RECT client{};
    RECT window{};
    RECT workArea{};
    std::vector<RECT> children;
    bool observed = false;
    int command = IDCANCEL;
    bool hasQuickClipboardControls = false;
    int languageSelection = -1;
    int anchorSelection = -1;
    int groupSelection = -1;
    bool tabsVerified = false;
    bool controlsHaveFonts = true;
    std::wstring caption;
    bool quitInsteadOfClosing = false;
    bool capture = false;
    bool captureSucceeded = true;

    bool Matches(HWND hwnd) const {
        wchar_t name[100]{};
        ::GetClassNameW(hwnd, name, 100);
        return className == name;
    }

    static LRESULT CALLBACK Observe(int code, WPARAM wParam, LPARAM lParam) {
        if (code >= 0 && activeProbe != nullptr) {
            const auto& message = *reinterpret_cast<CWPSTRUCT*>(lParam);
            if (message.message == WM_WINDOWPOSCHANGING && activeProbe->Matches(message.hwnd)) {
                auto& position = *reinterpret_cast<WINDOWPOS*>(message.lParam);
                if ((position.flags & SWP_SHOWWINDOW) != 0) {
                    // Exercise native layout without displaying or focusing a modal window.
                    position.flags &= ~SWP_SHOWWINDOW;
                }
            }
        }
        return ::CallNextHookEx(nullptr, code, wParam, lParam);
    }

    static VOID CALLBACK InspectAndClose(HWND, UINT, UINT_PTR, DWORD) {
        if (activeProbe == nullptr) return;
        ::KillTimer(nullptr, activeProbe->timer);
        ::EnumThreadWindows(::GetCurrentThreadId(), [](HWND hwnd, LPARAM) -> BOOL {
            if (!activeProbe->Matches(hwnd)) return TRUE;
            activeProbe->observed = true;
            ::GetClientRect(hwnd, &activeProbe->client);
            ::GetWindowRect(hwnd, &activeProbe->window);
            wchar_t title[200]{};
            ::GetWindowTextW(hwnd, title, 200);
            activeProbe->caption = title;
            const auto tabs = ::GetDlgItem(hwnd, 1025);
            if (tabs != nullptr) {
                const int pageControls[] = {1001, 1024, 1016};
                bool valid = TabCtrl_GetItemCount(tabs) == 3;
                for (int page = 0; page < 3; ++page) {
                    TabCtrl_SetCurSel(tabs, page);
                    NMHDR changed{tabs, 1025, TCN_SELCHANGE};
                    ::SendMessageW(hwnd, WM_NOTIFY, 1025, reinterpret_cast<LPARAM>(&changed));
                    for (int index = 0; index < 3; ++index) {
                        const auto control = ::GetDlgItem(hwnd, pageControls[index]);
                        valid = valid && control != nullptr &&
                            (((::GetWindowLongPtrW(control, GWL_STYLE) & WS_VISIBLE) != 0) == (index == page));
                    }
                    const wchar_t* pageNames[] = {L"general", L"appearance", L"data"};
                    const auto fileName = std::wstring(L"settings-") + winclipboardx::UiText(L"en-", L"zh-CN-") +
                        pageNames[page] + L".bmp";
                    if (activeProbe->capture)
                        activeProbe->captureSucceeded = activeProbe->captureSucceeded &&
                            winclipboardx::test::CaptureUiWindow(hwnd, fileName.c_str());
                }
                activeProbe->tabsVerified = valid;
            } else {
                const auto fileName = std::wstring(L"favorite-") + winclipboardx::UiText(L"en-", L"zh-CN-") +
                    (::GetDlgItem(hwnd, 1203) != nullptr ? L"text.bmp" : L"image.bmp");
                if (activeProbe->capture)
                    activeProbe->captureSucceeded = winclipboardx::test::CaptureUiWindow(hwnd, fileName.c_str());
            }
            if (activeProbe->groupSelection >= 0)
                ::SendDlgItemMessageW(hwnd, 1202, CB_SETCURSEL, activeProbe->groupSelection, 0);
            if (activeProbe->languageSelection >= 0)
                ::SendDlgItemMessageW(hwnd, 1023, CB_SETCURSEL, activeProbe->languageSelection, 0);
            if (activeProbe->anchorSelection >= 0)
                ::SendDlgItemMessageW(hwnd, 1024, CB_SETCURSEL, activeProbe->anchorSelection, 0);
            for (auto child = ::GetWindow(hwnd, GW_CHILD); child != nullptr;
                 child = ::GetWindow(child, GW_HWNDNEXT)) {
                RECT bounds{};
                ::GetWindowRect(child, &bounds);
                ::MapWindowPoints(nullptr, hwnd, reinterpret_cast<POINT*>(&bounds), 2);
                activeProbe->children.push_back(bounds);
                activeProbe->controlsHaveFonts = activeProbe->controlsHaveFonts &&
                    ::SendMessageW(child, WM_GETFONT, 0, 0) != 0;
                if (tabs != nullptr) {
                    wchar_t text[200]{};
                    ::GetWindowTextW(child, text, 200);
                    if (std::wstring(text).find(L"QuickClipboard") != std::wstring::npos)
                        activeProbe->hasQuickClipboardControls = true;
                }
            }
            if (activeProbe->quitInsteadOfClosing) ::PostQuitMessage(37);
            else ::PostMessageW(hwnd, WM_COMMAND, activeProbe->command, 0);
            return TRUE;
        }, 0);
    }

    explicit DialogGeometryProbe(const wchar_t* name, int closeCommand = IDCANCEL)
        : className(name), command(closeCommand) {
        MONITORINFO monitor{sizeof(monitor)};
        REQUIRE(::GetMonitorInfoW(::MonitorFromPoint(POINT{}, MONITOR_DEFAULTTOPRIMARY), &monitor));
        workArea = monitor.rcWork;
        owner = ::CreateWindowExW(0, L"STATIC", L"Synthetic dialog owner", WS_POPUP,
            workArea.right - 40, workArea.bottom - 40, 100, 100, nullptr, nullptr, ::GetModuleHandleW(nullptr), nullptr);
        REQUIRE(owner != nullptr);
        activeProbe = this;
        hook = ::SetWindowsHookExW(WH_CALLWNDPROC, Observe, nullptr, ::GetCurrentThreadId());
        REQUIRE(hook != nullptr);
        // This runs once the native dialog enters its normal message loop.
        timer = ::SetTimer(nullptr, 0, 1, InspectAndClose);
        REQUIRE(timer != 0);
    }

    ~DialogGeometryProbe() {
        ::KillTimer(nullptr, timer);
        ::UnhookWindowsHookEx(hook);
        activeProbe = nullptr;
        ::DestroyWindow(owner);
    }

    void Check() const {
        REQUIRE(observed);
        REQUIRE_FALSE(children.empty());
        CHECK(controlsHaveFonts);
        CHECK(captureSucceeded);
        for (const auto& child : children) {
            CHECK(child.left >= client.left);
            CHECK(child.top >= client.top);
            CHECK(child.right <= client.right);
            CHECK(child.bottom <= client.bottom);
        }
        CHECK(window.left >= workArea.left);
        CHECK(window.top >= workArea.top);
        if (window.right - window.left <= workArea.right - workArea.left) CHECK(window.right <= workArea.right);
        if (window.bottom - window.top <= workArea.bottom - workArea.top) CHECK(window.bottom <= workArea.bottom);
    }
};

}  // namespace

TEST_CASE("native favorite dialogs keep editable content and action buttons inside the client area") {
    struct RestoreLanguage {
        ~RestoreLanguage() { winclipboardx::SetUiLanguage(L"en"); }
    } restore;
    for (const auto* language : {L"en", L"zh-CN"}) {
        winclipboardx::SetUiLanguage(language);
        for (const auto kind : {winclipboardx::ItemKind::Text, winclipboardx::ItemKind::Image}) {
            DialogGeometryProbe probe(L"WinClipboardX.FavoriteEditDialog", IDOK);
            probe.capture = true;
            winclipboardx::FavoriteEditDialog dialog;
            probe.groupSelection = 1;
            const auto result = dialog.ShowModal(probe.owner, L"Synthetic title", L"Note", L"Synthetic body", L"Group", kind,
                {L"Group", L"Other"});
            REQUIRE(result.has_value());
            CHECK(result->title == L"Synthetic title");
            CHECK(result->groupName == L"Other");
            probe.Check();
        }
    }
}

TEST_CASE("native settings dialog keeps maintenance controls and action buttons inside the client area") {
    DialogGeometryProbe probe(L"WinClipboardX.SettingsDialog");
    auto settings = winclipboardx::Settings::Defaults();
    winclipboardx::SettingsDialog dialog;
    CHECK_FALSE(dialog.ShowModal(probe.owner, L"Synthetic data directory", settings));
    probe.Check();
    CHECK(probe.tabsVerified);
    CHECK(probe.window.bottom - probe.window.top < 600);
}

TEST_CASE("native settings pages preserve language and pointer placement selections in both languages") {
    struct RestoreLanguage {
        ~RestoreLanguage() { winclipboardx::SetUiLanguage(L"en"); }
    } restore;
    for (const auto* language : {L"en", L"zh-CN"}) {
        winclipboardx::SetUiLanguage(language);
        DialogGeometryProbe probe(L"WinClipboardX.SettingsDialog", IDOK);
        probe.capture = true;
        probe.languageSelection = 2;
        probe.anchorSelection = 3;
        auto settings = winclipboardx::Settings::Defaults();
        winclipboardx::SettingsDialog dialog;
        REQUIRE(dialog.ShowModal(probe.owner, L"Synthetic data directory", settings));
        CHECK(settings.uiLanguage == L"zh-CN");
        CHECK(settings.windowAnchorMode == L"top_left");
        CHECK(probe.caption == winclipboardx::UiText(L"WinClipboardX Settings", L"WinClipboardX 设置"));
        CHECK(probe.tabsVerified);
        CHECK_FALSE(probe.hasQuickClipboardControls);
        probe.Check();
    }
}

TEST_CASE("native modal dialogs clean up and preserve application quit requests") {
    for (const auto favorite : {false, true}) {
        DialogGeometryProbe probe(favorite ? L"WinClipboardX.FavoriteEditDialog" : L"WinClipboardX.SettingsDialog");
        probe.quitInsteadOfClosing = true;
        if (favorite) {
            winclipboardx::FavoriteEditDialog dialog;
            CHECK_FALSE(dialog.ShowModal(probe.owner, L"Title", L"Note").has_value());
        } else {
            auto settings = winclipboardx::Settings::Defaults();
            winclipboardx::SettingsDialog dialog;
            CHECK_FALSE(dialog.ShowModal(probe.owner, settings));
        }
        MSG quit{};
        REQUIRE(::PeekMessageW(&quit, nullptr, WM_QUIT, WM_QUIT, PM_REMOVE));
        CHECK(quit.wParam == 37);
        CHECK(::IsWindowEnabled(probe.owner));
        CHECK(::FindWindowW(probe.className.c_str(), nullptr) == nullptr);
    }
}
