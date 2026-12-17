#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <doctest/doctest.h>

#include <windows.h>
#include <commctrl.h>
#include <shellapi.h>

#include "platform/HotkeyManager.h"
#include "platform/TrayIcon.h"
#include "ui/MainWindow.h"
#include "ui/PreviewWindow.h"
#include "ui/UiLanguage.h"

namespace {
winclipboardx::PreviewWindowPlatformHooks HiddenTextPreviewHooks() {
    winclipboardx::PreviewWindowPlatformHooks hooks;
    hooks.applyVisibilityRequest = [](const auto&) { return true; };
    return hooks;
}
}  // namespace

TEST_CASE("hidden text preview drops both owners and the native page after a brief reuse window") {
    using namespace winclipboardx;
    int hides = 0;
    PreviewWindowCallbacks callbacks;
    callbacks.onHide = [&] { ++hides; };
    PreviewWindow window(callbacks, HiddenTextPreviewHooks());
    REQUIRE(window.Create(::GetModuleHandleW(nullptr)));
    const auto hwnd = window.Handle();
    auto body = std::make_shared<const std::wstring>(1024 * 1024, L'A');
    std::weak_ptr<const std::wstring> weak = body;
    window.ShowText(L"Generated", std::move(body), std::nullopt);
    const auto edit = ::FindWindowExW(hwnd, nullptr, L"EDIT", nullptr);
    const auto previous = ::FindWindowExW(hwnd, nullptr, L"BUTTON", UiText(L"Previous", L"上一页"));
    const auto next = ::FindWindowExW(hwnd, nullptr, L"BUTTON", UiText(L"Next", L"下一页"));
    REQUIRE(edit);
    REQUIRE(previous);
    REQUIRE(next);
    REQUIRE_FALSE(::IsWindowVisible(hwnd));
    REQUIRE(::GetWindowTextLengthW(edit) == 4096);
    window.Hide();
    window.Hide();
    REQUIRE_FALSE(weak.expired());
    window.OnPageCommand(next); // A delayed click must not advance the hidden control.
    CHECK_FALSE(::IsWindowEnabled(previous));
    window.ShowText(L"Immediate", weak.lock(), std::nullopt);
    REQUIRE(window.Content().textBody == weak.lock());
    REQUIRE(window.Content().Body().size() == 1024 * 1024);
    window.Hide();
    CHECK(hides == 2);

    // Dispatch only this hidden HWND's timer, never other tests' posted messages.
    MSG timer{};
    const auto deadline = ::GetTickCount64() + 6000;
    while (::GetTickCount64() < deadline) {
        if (::PeekMessageW(&timer, hwnd, WM_TIMER, WM_TIMER, PM_REMOVE) && timer.hwnd == hwnd) break;
        ::Sleep(5);
    }
    REQUIRE((timer.hwnd == hwnd && timer.message == WM_TIMER));
    ::DispatchMessageW(&timer);
    CHECK(weak.expired());
    CHECK_FALSE(window.PlatformState().lastShowRequest);
    CHECK(window.Content().kind == PreviewContentKind::None);
    CHECK(::GetWindowTextLengthW(edit) == 0);
    CHECK_FALSE(::SendMessageW(edit, EM_CANUNDO, 0, 0));
    CHECK(hides == 2);

    window.ShowText(L"New", std::wstring(4096, L'A') + L"new tail");
    ::SendMessageW(hwnd, WM_TIMER, timer.wParam, 0);
    REQUIRE(window.IsVisible());
    window.OnPageCommand(next);
    wchar_t tail[32]{};
    REQUIRE(::GetWindowTextW(edit, tail, 32) == 8);
    CHECK(std::wstring(tail) == L"new tail");
    window.Hide();
    CHECK(window.Content().Body().size() == 4104); // No timer for small bodies.
    window.ShowText(L"Another", std::wstring(65536, L'B'));
    window.Hide();
    ::SendMessageW(hwnd, WM_TIMER, timer.wParam, 0);
    CHECK(window.Content().Body().size() == 65536);
    CHECK(::GetWindowTextLengthW(edit) == 4096);
    REQUIRE_FALSE(::IsWindowVisible(hwnd));
}

TEST_CASE("hidden text preview releases on image switch and native destruction without invalidating snapshots") {
    using namespace winclipboardx;
    PreviewWindow window({}, HiddenTextPreviewHooks());
    REQUIRE(window.Create(::GetModuleHandleW(nullptr)));
    const auto hwnd = window.Handle();
    window.ShowText(L"Long", std::wstring(65536, L'X'));
    const auto edit = ::FindWindowExW(hwnd, nullptr, L"EDIT", nullptr);
    REQUIRE(edit);
    auto snapshot = window.PlatformState().lastShowRequest;
    REQUIRE(snapshot);
    const std::weak_ptr<const std::wstring> weak = snapshot->textBody;
    SUBCASE("size-based image") { window.ShowImage(L""); }
    SUBCASE("anchored image after hide") {
        window.Hide();
        window.ShowImage(L"", RECT{1, 1, 80, 80}, 320, 240);
    }
    SUBCASE("destroy while hidden") {
        window.Hide();
        REQUIRE(::DestroyWindow(hwnd));
        CHECK_FALSE(window.PlatformState().lastShowRequest);
        CHECK(window.Content().kind == PreviewContentKind::None);
    }
    if (window.Handle()) {
        CHECK_FALSE(::IsWindowVisible(hwnd));
        CHECK(window.Content().kind == PreviewContentKind::Image);
        REQUIRE(window.PlatformState().lastShowRequest);
        CHECK(window.PlatformState().lastShowRequest->kind == PreviewContentKind::Image);
    }
    CHECK(bool(snapshot->Body() == std::wstring(65536, L'X')));
    snapshot.reset();
    CHECK(weak.expired());
}

TEST_CASE("hidden text preview releases headless bodies and preserves a reentrant replacement") {
    using namespace winclipboardx;
    PreviewWindow* current = nullptr;
    PreviewWindowCallbacks callbacks;
    callbacks.onHide = [&] {
        CHECK_FALSE(current->PlatformState().lastShowRequest);
        current->ShowText(L"Next", L"replacement");
    };
    PreviewWindow window(callbacks, HiddenTextPreviewHooks());
    current = &window;
    REQUIRE(window.Create(nullptr));
    window.ShowText(L"Initial", std::wstring(65536, L'A'));
    const std::weak_ptr<const std::wstring> body = window.Content().textBody;
    window.Hide();
    CHECK(body.expired());
    CHECK(window.IsVisible());
    CHECK(window.Content().Body() == L"replacement");
    REQUIRE(window.PlatformState().lastShowRequest);
    CHECK(window.PlatformState().lastShowRequest->Body() == L"replacement");
}

TEST_CASE("p10 text preview reuses only a pristine first page of the same body") {
    struct SetTextObserver {
        static LRESULT CALLBACK Count(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam,
                                      UINT_PTR, DWORD_PTR context) {
            if (message == WM_SETTEXT) ++*reinterpret_cast<int*>(context);
            return ::DefSubclassProc(hwnd, message, wParam, lParam);
        }
    };
    // The observer's counter outlives the native window even if a REQUIRE aborts the test.
    int setTextCount = 0;
    bool positioned = true;
    winclipboardx::PreviewWindowPlatformHooks hooks;
    hooks.applyVisibilityRequest = [&positioned](const winclipboardx::PreviewWindowVisibilityRequest& request) {
        const bool ok = ::SetWindowPos(request.window, nullptr, request.x, request.y, request.width, request.height,
            (request.setWindowPosFlags & ~static_cast<UINT>(SWP_SHOWWINDOW)) | SWP_NOZORDER) != FALSE;
        positioned = positioned && ok;
        return ok;
    };
    winclipboardx::PreviewWindow window({}, hooks);
    REQUIRE(window.Create(::GetModuleHandleW(nullptr)));
    const RECT anchor{100, 100, 200, 140};

    std::wstring firstPage;
    for (int line = 0; line < 128; ++line) {
        firstPage += std::wstring(30, static_cast<wchar_t>(L'a' + line % 26));
        firstPage += L"\r\n";
    }
    REQUIRE(firstPage.size() == 4096);
    const std::wstring originalTail = L"original synthetic tail\r\nend";
    const auto body = std::make_shared<const std::wstring>(firstPage + originalTail);
    window.ShowText(L"Initial", body, anchor);
    const auto hwnd = window.Handle();
    const auto edit = ::FindWindowExW(hwnd, nullptr, L"Edit", nullptr);
    const auto previous = ::FindWindowExW(hwnd, nullptr, L"Button", winclipboardx::UiText(L"Previous", L"上一页"));
    const auto next = ::FindWindowExW(hwnd, nullptr, L"Button", winclipboardx::UiText(L"Next", L"下一页"));
    REQUIRE(edit != nullptr);
    REQUIRE(previous != nullptr);
    REQUIRE(next != nullptr);
    // The EDIT is created during the first ShowText, so install the observer afterward.
    REQUIRE(::SetWindowSubclass(edit, SetTextObserver::Count, 0xA10,
                                reinterpret_cast<DWORD_PTR>(&setTextCount)) != FALSE);

    auto readText = [](HWND control) {
        const int length = ::GetWindowTextLengthW(control);
        std::wstring text(length + 1, L'\0');
        const int copied = ::GetWindowTextW(control, text.data(), length + 1);
        text.resize(copied);
        return text;
    };
    auto checkFirstPage = [&](const std::shared_ptr<const std::wstring>& expectedBody, const std::wstring& expectedPage) {
        CHECK(readText(edit) == expectedPage);
        DWORD start = 0, end = 0;
        ::SendMessageW(edit, EM_GETSEL, reinterpret_cast<WPARAM>(&start), reinterpret_cast<LPARAM>(&end));
        CHECK(start == 0);
        CHECK(end == 0);
        CHECK(::SendMessageW(edit, EM_GETFIRSTVISIBLELINE, 0, 0) == 0);
        CHECK((::GetWindowLongPtrW(previous, GWL_STYLE) & WS_VISIBLE) != 0);
        CHECK((::GetWindowLongPtrW(next, GWL_STYLE) & WS_VISIBLE) != 0);
        CHECK(!::IsWindowEnabled(previous));
        CHECK(::IsWindowEnabled(next));
        CHECK(window.Content().textBody.get() == expectedBody.get());
        REQUIRE(window.PlatformState().lastShowRequest != nullptr);
        CHECK(window.PlatformState().lastShowRequest->textBody.get() == expectedBody.get());
        CHECK(window.IsVisible());
        CHECK(!::IsWindowVisible(hwnd));
        CHECK(positioned);
    };
    auto pageCommand = [hwnd](HWND button) {
        // Route the button notification directly: the parent remains hidden and inactive.
        ::SendMessageW(hwnd, WM_COMMAND, MAKEWPARAM(0, BN_CLICKED), reinterpret_cast<LPARAM>(button));
    };

    checkFirstPage(body, firstPage);
    window.Hide();
    CHECK(!window.IsVisible());
    const int beforePristine = setTextCount;
    window.ShowText(L"Reopened", body, anchor);
    CHECK(setTextCount == beforePristine); // This must actually avoid WM_SETTEXT on the EDIT.
    CHECK(window.Content().title == L"Reopened");
    CHECK(readText(hwnd) == L"Reopened");
    checkFirstPage(body, firstPage);

    // Exercise selection and scroll independently as well as together.
    for (int dirty = 0; dirty < 3; ++dirty) {
        CAPTURE(dirty);
        const bool select = dirty != 1;
        const bool scroll = dirty != 0;
        if (select) ::SendMessageW(edit, EM_SETSEL, 2, 8);
        if (scroll) ::SendMessageW(edit, WM_VSCROLL, SB_BOTTOM, 0);
        DWORD start = 0, end = 0;
        ::SendMessageW(edit, EM_GETSEL, reinterpret_cast<WPARAM>(&start), reinterpret_cast<LPARAM>(&end));
        REQUIRE(start == (select ? 2U : 0U));
        REQUIRE(end == (select ? 8U : 0U));
        REQUIRE((::SendMessageW(edit, EM_GETFIRSTVISIBLELINE, 0, 0) > 0) == scroll);
        window.Hide();
        const int before = setTextCount;
        window.ShowText(L"Dirty", body, anchor);
        CHECK(setTextCount > before);
        checkFirstPage(body, firstPage);
    }

    pageCommand(next);
    CHECK(readText(edit) == originalTail);
    CHECK(::IsWindowEnabled(previous));
    CHECK(!::IsWindowEnabled(next));
    window.Hide();
    const int beforeLaterPage = setTextCount;
    window.ShowText(L"First again", body, anchor);
    CHECK(setTextCount > beforeLaterPage);
    checkFirstPage(body, firstPage);
    pageCommand(next);
    CHECK(readText(edit) == originalTail);
    pageCommand(previous);
    checkFirstPage(body, firstPage);

    const std::wstring newTail = L"different synthetic tail\r\nend";
    auto replacement = std::make_shared<const std::wstring>(firstPage + newTail);
    REQUIRE(replacement.get() != body.get());
    std::weak_ptr<const std::wstring> replacementOwner = replacement;
    window.Hide();
    const int beforeReplacement = setTextCount;
    window.ShowText(L"Replacement", replacement, anchor);
    CHECK(setTextCount > beforeReplacement);
    checkFirstPage(replacement, firstPage);
    replacement.reset();
    auto heldReplacement = replacementOwner.lock();
    REQUIRE(heldReplacement != nullptr);
    CHECK(window.Content().textBody.get() == heldReplacement.get());
    pageCommand(next);
    CHECK(readText(edit) == newTail);
    CHECK(::IsWindowEnabled(previous));
    CHECK(!::IsWindowEnabled(next));
    pageCommand(previous);
    checkFirstPage(heldReplacement, firstPage);

    auto differentPage = firstPage;
    differentPage[3] = L'!';
    for (const auto& external : {differentPage, firstPage + L"!"}) { // Same length, or same prefix but longer.
        const int beforeExternal = setTextCount;
        REQUIRE(::SetWindowTextW(edit, external.c_str()) != FALSE);
        CHECK(setTextCount == beforeExternal + 1);
        CHECK(readText(edit) == external);
        window.Hide();
        const int beforeRestore = setTextCount;
        window.ShowText(L"Restored", heldReplacement, anchor);
        CHECK(setTextCount > beforeRestore);
        checkFirstPage(heldReplacement, firstPage);
    }
    const auto differentBody = std::make_shared<const std::wstring>(differentPage + L"another synthetic tail");
    window.Hide();
    const int beforeDifferentPage = setTextCount;
    window.ShowText(L"Different first page", differentBody, anchor);
    CHECK(setTextCount > beforeDifferentPage);
    checkFirstPage(differentBody, differentPage);
    pageCommand(next);
    CHECK(readText(edit) == L"another synthetic tail");
    CHECK(::RemoveWindowSubclass(edit, SetTextObserver::Count, 0xA10) != FALSE);
}

TEST_CASE("text preview resizes around the shorter page when switching between paged and short text") {
    struct Messages {
        int replacements = 0, sizes = 0, lengthAtSize = -1;
        int initialEditHeight = 0;
        static LRESULT CALLBACK OnCreate(HWND parent, UINT message, WPARAM w, LPARAM l, UINT_PTR, DWORD_PTR context) {
            if (message == WM_PARENTNOTIFY && LOWORD(w) == WM_CREATE) {
                const auto child = reinterpret_cast<HWND>(l);
                wchar_t name[16]{};
                RECT rect{};
                if (::GetClassNameW(child, name, 16) && ::lstrcmpiW(name, L"Edit") == 0 && ::GetWindowRect(child, &rect)) {
                    reinterpret_cast<Messages*>(context)->initialEditHeight = rect.bottom - rect.top;
                }
            }
            return ::DefSubclassProc(parent, message, w, l);
        }
        static LRESULT CALLBACK Observe(HWND edit, UINT message, WPARAM w, LPARAM l, UINT_PTR, DWORD_PTR context) {
            auto& seen = *reinterpret_cast<Messages*>(context);
            if (message == WM_SETTEXT) ++seen.replacements;
            if (message == WM_SIZE) {
                ++seen.sizes;
                seen.lengthAtSize = ::GetWindowTextLengthW(edit);
            }
            return ::DefSubclassProc(edit, message, w, l);
        }
    } seen;
    winclipboardx::PreviewWindowPlatformHooks hooks;
    hooks.applyVisibilityRequest = [](const auto&) { return true; }; // Keep the real controls off screen.
    winclipboardx::PreviewWindow window({}, hooks);
    REQUIRE(window.Create(::GetModuleHandleW(nullptr)));
    REQUIRE(::SetWindowSubclass(window.Handle(), Messages::OnCreate, 83, reinterpret_cast<DWORD_PTR>(&seen)));
    const auto body = std::make_shared<const std::wstring>(std::wstring(4096, L'x') + L"tail");
    window.ShowText(L"Long", body, std::nullopt);
    const auto edit = ::FindWindowExW(window.Handle(), nullptr, L"Edit", nullptr);
    const auto next = ::FindWindowExW(window.Handle(), nullptr, L"Button", winclipboardx::UiText(L"Next", L"下一页"));
    REQUIRE(edit != nullptr);
    REQUIRE(next != nullptr);
    REQUIRE(::SetWindowSubclass(edit, Messages::Observe, 56, reinterpret_cast<DWORD_PTR>(&seen)));
    const auto height = [edit] {
        RECT rect{};
        ::GetWindowRect(edit, &rect);
        return rect.bottom - rect.top;
    };
    const auto pagedHeight = height();
    CHECK(seen.initialEditHeight == pagedHeight);
    ::SendMessageW(edit, EM_SETSEL, 4, 10);
    ::SendMessageW(edit, WM_VSCROLL, SB_BOTTOM, 0);
    window.Hide();
    window.ShowText(L"Short", L"a\nb");
    CHECK(seen.replacements == 1);
    CHECK(seen.sizes == 1);
    CHECK(seen.lengthAtSize == 4); // Already formatted as CRLF, not the outgoing 4096-unit page.
    CHECK(height() > pagedHeight);
    CHECK((::GetWindowLongPtrW(next, GWL_STYLE) & WS_VISIBLE) == 0);
    CHECK(::SendMessageW(edit, EM_GETSEL, 0, 0) == 0);
    CHECK(::SendMessageW(edit, EM_GETFIRSTVISIBLELINE, 0, 0) == 0);
    wchar_t value[8]{};
    CHECK(::GetWindowTextW(edit, value, 8) == 4);
    CHECK(std::wstring(value) == L"a\r\nb");
    seen = {};
    window.ShowText(L"Long", body, std::nullopt);
    CHECK(seen.replacements == 1);
    CHECK(seen.sizes == 1);
    CHECK(seen.lengthAtSize == 4); // Resize before replacing the short text in the reverse direction.
    CHECK(::GetWindowTextLengthW(edit) == 4096);
    CHECK(height() == pagedHeight);
    CHECK((::GetWindowLongPtrW(next, GWL_STYLE) & WS_VISIBLE) != 0);
    CHECK(window.Content().textBody == body);
    ::SendMessageW(next, BM_CLICK, 0, 0);
    CHECK(::GetWindowTextW(edit, value, 8) == 4);
    CHECK(std::wstring(value) == L"tail");
    CHECK(::RemoveWindowSubclass(edit, Messages::Observe, 56));
}

TEST_CASE("main window exposes Win32-flavored create, child-control, and visibility requests through headless hooks") {
    const auto instance = reinterpret_cast<HINSTANCE>(0x1801);
    const auto hwnd = reinterpret_cast<HWND>(0x2801);
    const auto searchEdit = reinterpret_cast<HWND>(0x2802);
    const auto listControl = reinterpret_cast<HWND>(0x2803);

    std::optional<winclipboardx::MainWindowClassRequest> classRequest;
    std::optional<winclipboardx::MainWindowCreateRequest> createRequest;
    std::vector<winclipboardx::MainWindowChildControlRequest> childRequests;
    std::vector<winclipboardx::MainWindowTextControlUpdate> textUpdates;
    std::vector<winclipboardx::MainWindowListControlUpdate> listUpdates;
    std::vector<winclipboardx::MainWindowShowRequest> showRequests;
    std::vector<winclipboardx::MainWindowVisibilityRequest> visibilityRequests;
    int hideCallbacks = 0;

    winclipboardx::MainWindowCallbacks callbacks;
    callbacks.onShow = [&showRequests](const winclipboardx::MainWindowShowRequest& request) {
        showRequests.push_back(request);
    };
    callbacks.onHide = [&hideCallbacks]() {
        ++hideCallbacks;
    };

    winclipboardx::MainWindowPlatformHooks hooks;
    hooks.registerWindowClass =
        [&classRequest](const winclipboardx::MainWindowClassRequest& request) {
            classRequest = request;
            return static_cast<ATOM>(1);
        };
    hooks.createWindowFromRequest = [&createRequest, hwnd](
                                        const winclipboardx::MainWindowCreateRequest& request) {
        createRequest = request;
        return hwnd;
    };
    hooks.createChildControl = [&childRequests, searchEdit, listControl](
                                   const winclipboardx::MainWindowChildControlRequest& request) {
        childRequests.push_back(request);
        return childRequests.size() == 1 ? searchEdit : listControl;
    };
    hooks.setControlText = [&textUpdates](const winclipboardx::MainWindowTextControlUpdate& request) {
        textUpdates.push_back(request);
    };
    hooks.syncListContent = [&listUpdates](const winclipboardx::MainWindowListControlUpdate& request) {
        listUpdates.push_back(request);
    };
    hooks.applyVisibilityRequest =
        [&visibilityRequests](const winclipboardx::MainWindowVisibilityRequest& request) {
            visibilityRequests.push_back(request);
            return true;
        };

    winclipboardx::MainWindow window(callbacks, hooks);

    REQUIRE(window.Create(instance) == true);
    REQUIRE(classRequest.has_value());
    CHECK(classRequest->instance == instance);
    CHECK(classRequest->className == L"WinClipboardX.MainWindow");
    CHECK(classRequest->windowProcedure != nullptr);
    CHECK(classRequest->style == static_cast<UINT>(CS_HREDRAW | CS_VREDRAW));

    REQUIRE(createRequest.has_value());
    CHECK(createRequest->instance == instance);
    CHECK(createRequest->className == classRequest->className);
    CHECK(createRequest->windowTitle == L"WinClipboardX");
    CHECK((createRequest->style & WS_POPUP) != 0U);
    CHECK((createRequest->exStyle & WS_EX_TOOLWINDOW) != 0U);
    CHECK((createRequest->exStyle & WS_EX_TOPMOST) != 0U);
    CHECK((createRequest->exStyle & WS_EX_NOACTIVATE) == 0U);

    REQUIRE(childRequests.size() == 2);
    CHECK(childRequests[0].parent == hwnd);
    CHECK(childRequests[0].className == L"EDIT");
    CHECK((childRequests[0].style & WS_CHILD) != 0U);
    CHECK((childRequests[0].style & WS_VISIBLE) != 0U);
    CHECK((childRequests[0].style & WS_TABSTOP) != 0U);
    CHECK((childRequests[0].style & ES_AUTOHSCROLL) != 0U);
    CHECK(childRequests[1].parent == hwnd);
    CHECK(childRequests[1].className == WC_LISTVIEWW);
    CHECK((childRequests[1].style & WS_CHILD) != 0U);
    CHECK((childRequests[1].style & WS_VISIBLE) != 0U);
    CHECK((childRequests[1].style & LVS_REPORT) != 0U);
    CHECK((childRequests[1].style & LVS_SINGLESEL) != 0U);
    CHECK((childRequests[1].style & LVS_SHOWSELALWAYS) != 0U);
    CHECK((childRequests[1].style & WS_VSCROLL) != 0U);

    REQUIRE(window.PlatformState().lastClassRequest.has_value());
    CHECK(window.PlatformState().lastClassRequest->className == classRequest->className);
    REQUIRE(window.PlatformState().lastCreateRequest.has_value());
    CHECK(window.PlatformState().lastCreateRequest->windowTitle == L"WinClipboardX");
    REQUIRE(window.PlatformState().lastSearchControlRequest.has_value());
    CHECK(window.PlatformState().lastSearchControlRequest->className == L"EDIT");
    REQUIRE(window.PlatformState().lastListControlRequest.has_value());
    CHECK(window.PlatformState().lastListControlRequest->className == WC_LISTVIEWW);

    REQUIRE(textUpdates.size() >= 1);
    CHECK(textUpdates.back().control == searchEdit);
    CHECK(textUpdates.back().text == L"");

    REQUIRE(listUpdates.size() >= 1);
    CHECK(listUpdates.back().control == listControl);
    REQUIRE(listUpdates.back().content.columns.size() == 1);
    CHECK(listUpdates.back().content.columns[0].title == L"Clipboard");
    REQUIRE(listUpdates.back().content.rows.empty() == true);
    CHECK(listUpdates.back().content.rowTexts.empty());
    CHECK(listUpdates.back().content.selectedIndex == 0);

    window.SetSearch(L"needle");
    REQUIRE(textUpdates.size() >= 2);
    CHECK(textUpdates.back().control == searchEdit);
    CHECK(textUpdates.back().text == L"needle");

    window.SetRowCount(2);
    window.SetSelectedIndex(1);
    REQUIRE(listUpdates.size() >= 3);
    CHECK(listUpdates.back().control == listControl);
    REQUIRE(listUpdates.back().content.rows.size() == 2);
    CHECK(listUpdates.back().content.rows[0].primaryText == L"");
    CHECK(listUpdates.back().content.rows[1].secondaryText == L"");
    CHECK(listUpdates.back().content.rowTexts == std::vector<std::wstring>{L"", L""});
    CHECK(listUpdates.back().content.selectedIndex == 1);

    window.ShowPopup();

    REQUIRE(visibilityRequests.size() == 1);
    CHECK(visibilityRequests.back().window == hwnd);
    CHECK(visibilityRequests.back().insertAfter == HWND_TOPMOST);
    CHECK(visibilityRequests.back().width == 420);
    CHECK(visibilityRequests.back().height == 640);
    CHECK((visibilityRequests.back().setWindowPosFlags & SWP_SHOWWINDOW) != 0U);
    CHECK((visibilityRequests.back().setWindowPosFlags & SWP_NOACTIVATE) == 0U);
    CHECK((visibilityRequests.back().setWindowPosFlags & SWP_NOMOVE) == 0U);
    CHECK((visibilityRequests.back().setWindowPosFlags & SWP_NOSIZE) == 0U);

    REQUIRE(showRequests.size() == 1);
    CHECK(showRequests.back().activeTab == winclipboardx::PopupTab::History);
    CHECK(showRequests.back().focusTarget == winclipboardx::PopupFocusTarget::List);
    CHECK(showRequests.back().selectedIndex == 1);

    CHECK(window.PlatformState().showRequestCount == 1);
    REQUIRE(window.PlatformState().lastShowRequest.has_value());
    CHECK(window.PlatformState().lastShowRequest->focusTarget ==
          winclipboardx::PopupFocusTarget::List);

    window.HidePopup();

    REQUIRE(visibilityRequests.size() == 2);
    CHECK(visibilityRequests.back().window == hwnd);
    CHECK((visibilityRequests.back().setWindowPosFlags & SWP_HIDEWINDOW) != 0U);
    CHECK((visibilityRequests.back().setWindowPosFlags & SWP_NOZORDER) != 0U);
    CHECK((visibilityRequests.back().setWindowPosFlags & SWP_NOACTIVATE) != 0U);
    CHECK(hideCallbacks == 1);
    CHECK(window.PlatformState().hideRequestCount == 1);
    CHECK(window.State().IsVisible() == false);
}

TEST_CASE("main window uses configured popup focus and anchored geometry in headless visibility requests") {
    const auto hwnd = reinterpret_cast<HWND>(0x2815);
    const auto searchEdit = reinterpret_cast<HWND>(0x2816);
    const auto listControl = reinterpret_cast<HWND>(0x2817);
    std::vector<winclipboardx::MainWindowShowRequest> showRequests;
    std::vector<winclipboardx::MainWindowVisibilityRequest> visibilityRequests;

    winclipboardx::MainWindowCallbacks callbacks;
    callbacks.onShow = [&showRequests](const winclipboardx::MainWindowShowRequest& request) {
        showRequests.push_back(request);
    };

    winclipboardx::MainWindowPlatformHooks hooks;
    hooks.createWindow = [hwnd](HINSTANCE) {
        return hwnd;
    };
    hooks.createChildControl = [searchEdit, listControl](const winclipboardx::MainWindowChildControlRequest& request) {
        return request.className == L"EDIT" ? searchEdit : listControl;
    };
    hooks.resolveWorkArea = [](HWND) {
        return RECT{100, 50, 1100, 900};
    };
    hooks.applyVisibilityRequest =
        [&visibilityRequests](const winclipboardx::MainWindowVisibilityRequest& request) {
            visibilityRequests.push_back(request);
            return true;
        };

    winclipboardx::MainWindow window(callbacks, hooks);

    REQUIRE(window.Create(nullptr) == true);
    window.SetAutoFocusSearch(true);
    window.SetWindowMetrics(480, 640, L"bottom_right");
    window.ShowPopup();

    REQUIRE(window.PlatformState().lastCreateRequest.has_value());
    CHECK(window.PlatformState().lastCreateRequest->width == 480);
    CHECK(window.PlatformState().lastCreateRequest->height == 640);

    REQUIRE(showRequests.size() == 1);
    CHECK(showRequests.back().focusTarget == winclipboardx::PopupFocusTarget::Search);

    REQUIRE(visibilityRequests.size() == 1);
    CHECK(visibilityRequests.back().window == hwnd);
    CHECK(visibilityRequests.back().width == 480);
    CHECK(visibilityRequests.back().height == 640);
    CHECK(visibilityRequests.back().x == 620);
    CHECK(visibilityRequests.back().y == 260);
    CHECK((visibilityRequests.back().setWindowPosFlags & SWP_SHOWWINDOW) != 0U);
    CHECK((visibilityRequests.back().setWindowPosFlags & SWP_NOMOVE) == 0U);
    CHECK((visibilityRequests.back().setWindowPosFlags & SWP_NOSIZE) == 0U);
}

TEST_CASE("main window anchors the popup to the cursor monitor before falling back to window work area") {
    const auto hwnd = reinterpret_cast<HWND>(0x2818);
    const auto searchEdit = reinterpret_cast<HWND>(0x2819);
    const auto listControl = reinterpret_cast<HWND>(0x2820);
    std::vector<winclipboardx::MainWindowVisibilityRequest> visibilityRequests;

    winclipboardx::MainWindowPlatformHooks hooks;
    hooks.createWindow = [hwnd](HINSTANCE) {
        return hwnd;
    };
    hooks.createChildControl = [searchEdit, listControl](const winclipboardx::MainWindowChildControlRequest& request) {
        return request.className == L"EDIT" ? searchEdit : listControl;
    };
    POINT cursor{2200, 1000};
    hooks.readCursorPosition = [&cursor] {
        return std::optional{cursor};
    };
    hooks.resolveWorkAreaForPoint = [](POINT point) -> std::optional<RECT> {
        if (point.x >= 1280) {
            return RECT{1280, 0, 2560, 1440};
        }

        return RECT{0, 0, 1280, 1024};
    };
    hooks.resolveWorkArea = [](HWND) {
        return RECT{0, 0, 1280, 1024};
    };
    hooks.applyVisibilityRequest =
        [&visibilityRequests](const winclipboardx::MainWindowVisibilityRequest& request) {
            visibilityRequests.push_back(request);
            return true;
        };

    winclipboardx::MainWindow window({}, hooks);

    REQUIRE(window.Create(nullptr) == true);
    window.SetWindowMetrics(480, 640, L"bottom_right");
    window.ShowPopup();

    REQUIRE(visibilityRequests.size() == 1);
    CHECK(visibilityRequests.back().x == 1708);
    CHECK(visibilityRequests.back().y == 348);

    window.SetRowCount(3);
    window.SetSelectedIndex(2);
    REQUIRE(window.PlatformState().lastSearchControlRequest.has_value());
    const auto& edit = *window.PlatformState().lastSearchControlRequest;
    cursor = POINT{1708 + edit.x - 1, 348 + edit.y};
    REQUIRE(window.RoutePointerUp(POINT{edit.x - 1, edit.y}, 0)); // Click the frame, not the native edit.
    CHECK(window.State().FocusTarget() == winclipboardx::PopupFocusTarget::Search);
    CHECK(window.State().SelectedIndex() == 2);
    REQUIRE(window.RouteKeyDown('F', winclipboardx::MainWindowKeyModifiers{false, true}));
    CHECK(window.State().SelectedIndex() == 2);
    CHECK(visibilityRequests.size() == 1);

    window.HidePopup();
    cursor = POINT{900, 900};
    window.FocusSearch();
    REQUIRE(visibilityRequests.size() == 3);
    CHECK(visibilityRequests.back().x == 408);
    CHECK(visibilityRequests.back().y == 248);
}

TEST_CASE("main window routes child-control notifications through headless read hooks") {
    const auto windowHandle = reinterpret_cast<HWND>(0x2810);
    const auto searchEdit = reinterpret_cast<HWND>(0x2811);
    const auto listControl = reinterpret_cast<HWND>(0x2812);

    std::wstring simulatedSearch = L"";
    int simulatedSelection = 0;
    std::vector<HWND> textReadRequests;
    std::vector<HWND> selectionReadRequests;

    winclipboardx::MainWindowPlatformHooks hooks;
    hooks.createWindow = [windowHandle](HINSTANCE) {
        return windowHandle;
    };
    hooks.createChildControl = [searchEdit, listControl](const winclipboardx::MainWindowChildControlRequest& request) {
        return request.className == L"EDIT" ? searchEdit : listControl;
    };
    hooks.readControlText = [&textReadRequests, &simulatedSearch](HWND control) {
        textReadRequests.push_back(control);
        return simulatedSearch;
    };
    hooks.readListSelection = [&selectionReadRequests, &simulatedSelection](HWND control) {
        selectionReadRequests.push_back(control);
        return simulatedSelection;
    };

    winclipboardx::MainWindow window({}, hooks);

    REQUIRE(window.Create(nullptr) == true);
    window.SetRowCount(4);
    window.ShowPopup();

    simulatedSearch = L"needle";
    CHECK(window.RouteControlNotification(searchEdit, EN_CHANGE) == true);
    CHECK(window.State().Search() == L"needle");
    REQUIRE(textReadRequests.empty() == false);
    CHECK(textReadRequests.back() == searchEdit);

    simulatedSelection = 3;
    CHECK(window.RouteControlNotification(listControl, LVN_ITEMCHANGED) == true);
    CHECK(window.State().SelectedIndex() == 3);
    CHECK(selectionReadRequests == std::vector<HWND>{listControl});
}

TEST_CASE("preview window exposes structured text content through a headless-safe request seam") {
    std::vector<winclipboardx::PreviewWindowShowRequest> showRequests;

    winclipboardx::PreviewWindowCallbacks callbacks;
    callbacks.onShow = [&showRequests](const winclipboardx::PreviewWindowShowRequest& request) {
        showRequests.push_back(request);
    };

    winclipboardx::PreviewWindow window(callbacks);

    REQUIRE(window.Create(nullptr) == true);

    window.ShowText(L"Clipboard preview", L"alpha\nbeta");

    REQUIRE(showRequests.size() == 1);
    CHECK(showRequests.back().kind == winclipboardx::PreviewContentKind::Text);
    CHECK(showRequests.back().title == L"Clipboard preview");
    CHECK(showRequests.back().Body() == L"alpha\nbeta");
    CHECK(showRequests.back().imagePath.empty());
    CHECK(window.Content().kind == winclipboardx::PreviewContentKind::Text);
    CHECK(window.Content().title == L"Clipboard preview");
    CHECK(window.Content().Body() == L"alpha\nbeta");
}

TEST_CASE("px1593 long preview callback and displayed content share an owning snapshot") {
    winclipboardx::PreviewWindow* current = nullptr;
    winclipboardx::PreviewWindowCallbacks callbacks;
    callbacks.onShow = [&](const winclipboardx::PreviewWindowShowRequest& r) {
        CHECK(r.Body().data() == current->Content().Body().data());
        CHECK(&r == current->PlatformState().lastShowRequest.get());
    };
    winclipboardx::PreviewWindow window(callbacks);
    current = &window;
    REQUIRE(window.Create(nullptr));
    const std::wstring original = std::wstring(32768, L'x') + L"\r\nend";
    window.ShowText(L"first", original);
    const auto snapshot = window.PlatformState().lastShowRequest;
    REQUIRE(static_cast<bool>(snapshot));
    window.ShowText(L"second", L"replacement");
    CHECK(snapshot->Body() == original);
    CHECK(window.Content().Body() == L"replacement");
}

TEST_CASE("anchored text preview wraps and scrolls without activation or resetting on move") {
    winclipboardx::PreviewWindow window({}, HiddenTextPreviewHooks());
    REQUIRE(window.Create(GetModuleHandleW(nullptr)));
    const RECT anchor{100, 100, 200, 140};
    const std::wstring token(3000, L'x');
    const std::wstring body = L"literal & text\n" + token + L"\nlast line";
    window.ShowText(L"A & B", body, anchor);
    const auto hwnd = window.Handle();
    REQUIRE_FALSE(::IsWindowVisible(hwnd));
    const auto edit = FindWindowExW(hwnd, nullptr, L"Edit", nullptr);
    REQUIRE(edit != nullptr);
    CHECK((GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_NOACTIVATE) != 0);
    CHECK(SendMessageW(hwnd, WM_MOUSEACTIVATE, 0, 0) == MA_NOACTIVATE);
    const std::wstring expected = L"literal & text\r\n" + token + L"\r\nlast line";
    const int length = GetWindowTextLengthW(edit);
    REQUIRE(length == static_cast<int>(expected.size()));
    std::wstring actual(length + 1, L'\0');
    GetWindowTextW(edit, actual.data(), length + 1);
    actual.resize(length);
    CHECK(actual == expected);
    CHECK(SendMessageW(edit, EM_GETLINECOUNT, 0, 0) > 3);
    SendMessageW(edit, WM_VSCROLL, SB_BOTTOM, 0);
    const auto firstLine = SendMessageW(edit, EM_GETFIRSTVISIBLELINE, 0, 0);
    CHECK(firstLine > 0);
    window.MoveText(RECT{150, 150, 250, 190});
    window.MoveText(anchor);
    CHECK(SendMessageW(edit, EM_GETFIRSTVISIBLELINE, 0, 0) == firstLine);
    REQUIRE(window.PlatformState().lastVisibilityRequest.has_value());
    CHECK((window.PlatformState().lastVisibilityRequest->setWindowPosFlags & SWP_NOACTIVATE) != 0);
    CHECK((window.PlatformState().lastVisibilityRequest->setWindowPosFlags & SWP_NOMOVE) == 0);
    window.ShowImage(L"");
    CHECK((::GetWindowLongPtrW(edit, GWL_STYLE) & WS_VISIBLE) == 0);
    CHECK(window.Content().kind == winclipboardx::PreviewContentKind::Image);
    CHECK_FALSE(window.Content().textBody);
}

TEST_CASE("large text preview pages preserve boundaries content selection and navigation") {
    winclipboardx::PreviewWindow window({}, HiddenTextPreviewHooks());
    REQUIRE(window.Create(GetModuleHandleW(nullptr)));
    const RECT anchor{100, 100, 200, 140};
    std::wstring body(4095, L'a');
    body += L"\r\n";
    body += std::wstring(4093, L'b');
    body += static_cast<wchar_t>(0xD83D);
    body += static_cast<wchar_t>(0xDE00);
    body += L"\nend\rfinal";
    window.ShowText(L"Paged", body, anchor);
    const auto hwnd = window.Handle();
    REQUIRE_FALSE(::IsWindowVisible(hwnd));
    const auto edit = FindWindowExW(hwnd, nullptr, L"Edit", nullptr);
    const auto previous = FindWindowExW(hwnd, nullptr, L"Button", winclipboardx::UiText(L"Previous", L"上一页"));
    const auto next = FindWindowExW(hwnd, nullptr, L"Button", winclipboardx::UiText(L"Next", L"下一页"));
    REQUIRE(edit != nullptr);
    REQUIRE(previous != nullptr);
    REQUIRE(next != nullptr);
    CHECK((::GetWindowLongPtrW(previous, GWL_STYLE) & WS_VISIBLE) != 0);
    CHECK(!IsWindowEnabled(previous));
    CHECK(IsWindowEnabled(next));
    auto readPage = [edit]() {
        const int length = GetWindowTextLengthW(edit);
        std::wstring text(length + 1, L'\0');
        GetWindowTextW(edit, text.data(), length + 1);
        text.resize(length);
        return text;
    };
    const auto first = readPage();
    CHECK(first == std::wstring(4095, L'a'));
    SendMessageW(edit, EM_SETSEL, 2, 8);
    DWORD selectionStart = 0, selectionEnd = 0;
    SendMessageW(edit, EM_GETSEL, reinterpret_cast<WPARAM>(&selectionStart), reinterpret_cast<LPARAM>(&selectionEnd));
    CHECK(selectionStart == 2);
    CHECK(selectionEnd == 8);
    SendMessageW(edit, WM_VSCROLL, SB_BOTTOM, 0);
    const auto firstLine = SendMessageW(edit, EM_GETFIRSTVISIBLELINE, 0, 0);
    CHECK(firstLine > 0);
    window.MoveText(RECT{150, 150, 250, 190});
    CHECK(SendMessageW(edit, EM_GETFIRSTVISIBLELINE, 0, 0) == firstLine);
    SendMessageW(next, BM_CLICK, 0, 0);
    const auto second = readPage();
    CHECK(second == L"\r\n" + std::wstring(4093, L'b'));
    CHECK(IsWindowEnabled(previous));
    SendMessageW(next, BM_CLICK, 0, 0);
    const auto third = readPage();
    std::wstring expectedTail;
    expectedTail += static_cast<wchar_t>(0xD83D);
    expectedTail += static_cast<wchar_t>(0xDE00);
    expectedTail += L"\r\nend\r\nfinal";
    CHECK(third == expectedTail);
    CHECK(!IsWindowEnabled(next));
    CHECK(window.Content().Body() == body);
    SendMessageW(previous, BM_CLICK, 0, 0);
    CHECK(readPage() == second);
    SendMessageW(previous, BM_CLICK, 0, 0);
    CHECK(readPage() == first);
    window.ShowText(L"Small", L"a\nb", anchor);
    CHECK(readPage() == L"a\r\nb");
    CHECK((::GetWindowLongPtrW(previous, GWL_STYLE) & WS_VISIBLE) == 0);
    CHECK((::GetWindowLongPtrW(next, GWL_STYLE) & WS_VISIBLE) == 0);
    window.ShowText(L"Again", body, anchor);
    CHECK(readPage() == first);
    window.ShowImage(L"");
    CHECK((::GetWindowLongPtrW(previous, GWL_STYLE) & WS_VISIBLE) == 0);
    CHECK((::GetWindowLongPtrW(next, GWL_STYLE) & WS_VISIBLE) == 0);
}

TEST_CASE("tray icon builds shell notify requests that can be intercepted headlessly") {
    const auto hwnd = reinterpret_cast<HWND>(0x2802);

    std::vector<winclipboardx::TrayIconShellRequest> shellRequests;

    winclipboardx::TrayIconCallbacks callbacks;
    callbacks.shellNotifyIcon = [&shellRequests](const winclipboardx::TrayIconShellRequest& request) {
        shellRequests.push_back(request);
        return true;
    };

    winclipboardx::TrayIcon tray(callbacks);

    REQUIRE(tray.Create(hwnd) == true);
    REQUIRE(shellRequests.size() == 1);
    CHECK(shellRequests.front().message == NIM_ADD);
    CHECK(shellRequests.front().data.hWnd == hwnd);
    CHECK(shellRequests.front().data.uCallbackMessage == tray.CallbackMessage());
    CHECK((shellRequests.front().data.uFlags & NIF_MESSAGE) != 0U);
    CHECK((shellRequests.front().data.uFlags & NIF_TIP) != 0U);
    CHECK((shellRequests.front().data.uFlags & NIF_ICON) != 0U);
    CHECK(std::wstring(shellRequests.front().data.szTip) == L"WinClipboardX");

    REQUIRE(tray.LastShellRequest().has_value());
    CHECK(tray.LastShellRequest()->message == NIM_ADD);

    tray.Destroy();

    REQUIRE(shellRequests.size() == 2);
    CHECK(shellRequests.back().message == NIM_DELETE);
    CHECK(shellRequests.back().data.hWnd == hwnd);
    CHECK(shellRequests.back().data.uID == shellRequests.front().data.uID);
    REQUIRE(tray.LastShellRequest().has_value());
    CHECK(tray.LastShellRequest()->message == NIM_DELETE);
    CHECK(tray.IsCreated() == false);
}

TEST_CASE("hotkey manager records request-shaped registration and unregistration intent without global side effects") {
    const auto hwnd = reinterpret_cast<HWND>(0x2803);

    std::vector<winclipboardx::HotkeyRegistration> registrationRequests;
    std::vector<winclipboardx::HotkeyRegistration> unregistrationRequests;

    winclipboardx::HotkeyManagerCallbacks callbacks;
    callbacks.registerHotkeyRequest =
        [&registrationRequests](const winclipboardx::HotkeyRegistration& registration) {
            registrationRequests.push_back(registration);
            return true;
        };
    callbacks.unregisterHotkeyRequest =
        [&unregistrationRequests](const winclipboardx::HotkeyRegistration& registration) {
            unregistrationRequests.push_back(registration);
        };

    winclipboardx::HotkeyManager manager(callbacks);

    REQUIRE(manager.RegisterToggleHotkey(hwnd, 17, L"win + shift + v") == true);
    REQUIRE(registrationRequests.size() == 1);
    CHECK(registrationRequests.front().ownerWindow == hwnd);
    CHECK(registrationRequests.front().id == 17);
    CHECK(registrationRequests.front().hotkeyText == L"win + shift + v");
    CHECK(registrationRequests.front().canonicalHotkeyText == L"Shift+Win+V");
    CHECK(registrationRequests.front().virtualKey == static_cast<UINT>(L'V'));
    CHECK(registrationRequests.front().modifiers == static_cast<UINT>(MOD_SHIFT | MOD_WIN));

    REQUIRE(manager.HasRegistrationAttempt() == true);
    CHECK(manager.LastRegistrationAttempt().ownerWindow == hwnd);
    CHECK(manager.LastRegistrationAttempt().id == 17);
    CHECK(manager.LastRegistrationAttempt().canonicalHotkeyText == L"Shift+Win+V");
    CHECK(manager.LastRegistrationAttempt().virtualKey == static_cast<UINT>(L'V'));
    CHECK(manager.LastRegistrationAttempt().modifiers == static_cast<UINT>(MOD_SHIFT | MOD_WIN));

    manager.Unregister(hwnd, 17);

    REQUIRE(manager.HasUnregistrationRequest() == true);
    CHECK(manager.LastUnregistrationRequest().ownerWindow == hwnd);
    CHECK(manager.LastUnregistrationRequest().id == 17);
    CHECK(manager.LastUnregistrationRequest().canonicalHotkeyText == L"Shift+Win+V");
    REQUIRE(unregistrationRequests.size() == 1);
    CHECK(unregistrationRequests.front().ownerWindow == hwnd);
    CHECK(unregistrationRequests.front().id == 17);
    CHECK(unregistrationRequests.front().canonicalHotkeyText == L"Shift+Win+V");
    CHECK(manager.HasRegistration() == false);
}
