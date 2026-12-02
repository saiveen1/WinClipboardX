#include "ui/FavoriteEditDialog.h"
#include "ui/DialogLayout.h"
#include "ui/UiLanguage.h"

#include <array>
#include <utility>

namespace winclipboardx {
namespace {

constexpr wchar_t kFavoriteEditDialogClassName[] = L"WinClipboardX.FavoriteEditDialog";
constexpr int kDialogWidth = 560;
constexpr int kRowHeight = 28;
constexpr int kInputWidth = 500;
constexpr int kMargin = 24;
constexpr int kButtonWidth = 90;
constexpr int kButtonHeight = 32;
constexpr int kContentHeight = 140;

enum FavoriteEditDialogControlId : int {
    kTitleEditId = 1200,
    kNoteEditId = 1201,
    kGroupEditId = 1202,
    kContentEditId = 1203,
    kOkButtonId = 1,
    kCancelButtonId = 2,
};

struct NativeFavoriteEditDialogContext {
    FavoriteEditDialogState state{};
    bool accepted = false;
    HWND ownerWindow = nullptr;
    HWND window = nullptr;
    HWND titleEdit = nullptr;
    HWND noteEdit = nullptr;
    HWND groupEdit = nullptr;
    HWND contentEdit = nullptr;
};

std::wstring ReadWindowTextValue(HWND control) {
    const auto length = ::GetWindowTextLengthW(control);
    std::wstring text(static_cast<size_t>(std::max(length, 0)) + 1, L'\0');
    const auto copied = ::GetWindowTextW(control, text.data(), static_cast<int>(text.size()));
    text.resize(static_cast<size_t>(std::max(copied, 0)));
    return text;
}

void ApplyContextToState(NativeFavoriteEditDialogContext& context) {
    context.state.title = ReadWindowTextValue(context.titleEdit);
    context.state.note = ReadWindowTextValue(context.noteEdit);
    if (context.groupEdit != nullptr) {
        context.state.groupName = ReadWindowTextValue(context.groupEdit);
    }
    if (context.contentEdit != nullptr && context.state.kind == ItemKind::Text) {
        context.state.textContent = ReadWindowTextValue(context.contentEdit);
    }
}

LRESULT CALLBACK FavoriteEditDialogProcedure(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    auto* context = reinterpret_cast<NativeFavoriteEditDialogContext*>(::GetWindowLongPtrW(hwnd, GWLP_USERDATA));

    if (message == WM_NCCREATE) {
        const auto* create = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        auto* createContext = reinterpret_cast<NativeFavoriteEditDialogContext*>(create->lpCreateParams);
        ::SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(createContext));
        if (createContext != nullptr) {
            createContext->window = hwnd;
        }
        return TRUE;
    }

    switch (message) {
        case WM_CTLCOLORSTATIC:
        case WM_CTLCOLORBTN:
            return DialogControlBackground(wParam);
        case WM_COMMAND:
            if (context == nullptr) {
                break;
            }

            switch (LOWORD(wParam)) {
                case kOkButtonId:
                    ApplyContextToState(*context);
                    context->accepted = true;
                    ::DestroyWindow(hwnd);
                    return 0;
                case kCancelButtonId:
                    context->accepted = false;
                    ::DestroyWindow(hwnd);
                    return 0;
                default:
                    break;
            }
            break;
        case WM_CLOSE:
            if (context != nullptr) {
                context->accepted = false;
            }
            ::DestroyWindow(hwnd);
            return 0;
        default:
            break;
    }

    return DefWindowProcW(hwnd, message, wParam, lParam);
}

ATOM EnsureFavoriteEditDialogClass(HINSTANCE instance) {
    WNDCLASSW windowClass{};
    windowClass.lpfnWndProc = FavoriteEditDialogProcedure;
    windowClass.hInstance = instance;
    windowClass.lpszClassName = kFavoriteEditDialogClassName;
    windowClass.hCursor = ::LoadCursorW(nullptr, IDC_ARROW);
    windowClass.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);

    ::SetLastError(ERROR_SUCCESS);
    const auto atom = ::RegisterClassW(&windowClass);
    if (atom != 0) {
        return atom;
    }

    return ::GetLastError() == ERROR_CLASS_ALREADY_EXISTS ? static_cast<ATOM>(1) : 0;
}

HWND CreateLabel(HINSTANCE instance, HWND parent, const wchar_t* text, int x, int y, int width) {
    return ::CreateWindowExW(
        0,
        L"STATIC",
        text,
        WS_CHILD | WS_VISIBLE,
        x,
        y,
        width,
        kRowHeight,
        parent,
        nullptr,
        instance,
        nullptr);
}

HWND CreateSingleLineEdit(
    HINSTANCE instance,
    HWND parent,
    int controlId,
    const std::wstring& text,
    int x,
    int y,
    int width = kInputWidth) {
    return ::CreateWindowExW(
        WS_EX_CLIENTEDGE,
        L"EDIT",
        text.c_str(),
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL,
        x,
        y,
        width,
        kRowHeight,
        parent,
        reinterpret_cast<HMENU>(static_cast<INT_PTR>(controlId)),
        instance,
        nullptr);
}

HWND CreateMultiLineEdit(
    HINSTANCE instance,
    HWND parent,
    int controlId,
    const std::wstring& text,
    int x,
    int y,
    int width,
    int height) {
    return ::CreateWindowExW(
        WS_EX_CLIENTEDGE,
        L"EDIT",
        text.c_str(),
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_MULTILINE | ES_AUTOVSCROLL | WS_VSCROLL,
        x,
        y,
        width,
        height,
        parent,
        reinterpret_cast<HMENU>(static_cast<INT_PTR>(controlId)),
        instance,
        nullptr);
}

bool RunNativeFavoriteEditDialog(const FavoriteEditDialogIntent& intent, FavoriteEditDialogState& state) {
    if (intent.ownerWindow == nullptr || ::IsWindow(intent.ownerWindow) == FALSE) {
        return false;
    }

    const auto instance = ::GetModuleHandleW(nullptr);
    if (instance == nullptr || EnsureFavoriteEditDialogClass(instance) == 0) {
        return false;
    }

    NativeFavoriteEditDialogContext context;
    context.state = state;
    context.ownerWindow = intent.ownerWindow;

    const auto window = ::CreateWindowExW(
        WS_EX_DLGMODALFRAME | WS_EX_CONTROLPARENT,
        kFavoriteEditDialogClassName,
        UiText(L"Edit Favorite", L"编辑收藏"),
        WS_CAPTION | WS_POPUP | WS_SYSMENU,
        CW_USEDEFAULT,
        CW_USEDEFAULT,
        kDialogWidth,
        1,
        intent.ownerWindow,
        nullptr,
        instance,
        &context);
    if (window == nullptr) {
        return false;
    }
    ::SetWindowTextW(window, UiText(L"Edit Favorite", L"编辑收藏"));

    int row = kMargin;
    CreateLabel(instance, window, UiText(L"Title", L"标题"), kMargin, row, kInputWidth);
    row += kRowHeight;
    context.titleEdit = CreateSingleLineEdit(instance, window, kTitleEditId, state.title, kMargin, row, kInputWidth);
    row += kRowHeight + 10;

    CreateLabel(instance, window, UiText(L"Note", L"备注"), kMargin, row, kInputWidth);
    row += kRowHeight;
    context.noteEdit = CreateSingleLineEdit(instance, window, kNoteEditId, state.note, kMargin, row, kInputWidth);
    row += kRowHeight + 10;

    CreateLabel(instance, window, UiText(L"Group", L"分组"), kMargin, row, kInputWidth);
    row += kRowHeight;
    context.groupEdit = ::CreateWindowExW(0, L"COMBOBOX", nullptr,
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_VSCROLL | CBS_DROPDOWN | CBS_AUTOHSCROLL,
        kMargin, row, kInputWidth, kRowHeight * 8, window, reinterpret_cast<HMENU>(kGroupEditId), instance, nullptr);
    for (const auto& group : intent.availableGroups) {
        ::SendMessageW(context.groupEdit, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(group.c_str()));
    }
    const auto selected = ::SendMessageW(context.groupEdit, CB_FINDSTRINGEXACT, -1,
        reinterpret_cast<LPARAM>(state.groupName.c_str()));
    if (selected != CB_ERR) ::SendMessageW(context.groupEdit, CB_SETCURSEL, selected, 0);
    ::SetWindowTextW(context.groupEdit, state.groupName.c_str());
    row += kRowHeight + 10;

    if (state.kind == ItemKind::Text) {
        CreateLabel(instance, window, UiText(L"Content", L"内容"), kMargin, row, kInputWidth);
        row += kRowHeight;
        context.contentEdit = CreateMultiLineEdit(
            instance,
            window,
            kContentEditId,
            state.textContent,
            kMargin,
            row,
            kInputWidth,
            kContentHeight);
        row += kContentHeight + 12;
    }

    const auto cancelLeft = kDialogWidth - kMargin - kButtonWidth - 20;
    const auto okLeft = cancelLeft - kButtonWidth - 8;
    ::CreateWindowExW(
        0,
        L"BUTTON",
        UiText(L"Save", L"保存"),
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON,
        okLeft,
        row,
        kButtonWidth,
        kButtonHeight,
        window,
        reinterpret_cast<HMENU>(static_cast<INT_PTR>(kOkButtonId)),
        instance,
        nullptr);
    ::CreateWindowExW(
        0,
        L"BUTTON",
        UiText(L"Cancel", L"取消"),
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
        cancelLeft,
        row,
        kButtonWidth,
        kButtonHeight,
        window,
        reinterpret_cast<HMENU>(static_cast<INT_PTR>(kCancelButtonId)),
        instance,
        nullptr);

    StyleDialogControls(window);
    FitDialogToChildren(window, intent.ownerWindow, kMargin);
    ::EnableWindow(intent.ownerWindow, FALSE);
    ::ShowWindow(window, SW_SHOW);
    ::SetForegroundWindow(window);
    ::SetActiveWindow(window);
    ::SetFocus(context.titleEdit);

    MSG message{};
    while (::IsWindow(window) != FALSE && ::GetMessageW(&message, nullptr, 0, 0) > 0) {
        if (::IsDialogMessageW(window, &message) == FALSE) {
            ::TranslateMessage(&message);
            ::DispatchMessageW(&message);
        }
    }

    if (::IsWindow(window) != FALSE) ::DestroyWindow(window);
    if (message.message == WM_QUIT) ::PostQuitMessage(static_cast<int>(message.wParam));

    ::EnableWindow(intent.ownerWindow, TRUE);
    ::SetActiveWindow(intent.ownerWindow);
    ::SetForegroundWindow(intent.ownerWindow);

    if (!context.accepted) {
        return false;
    }

    state = context.state;
    return true;
}

}  // namespace

FavoriteEditDialog::FavoriteEditDialog(ShowHandler showHandler)
    : showHandler_(std::move(showHandler)) {}

std::optional<FavoriteEditResult> FavoriteEditDialog::ShowModal(
    HWND ownerWindow,
    const std::wstring& title,
    const std::wstring& note,
    const std::wstring& textContent,
    const std::wstring& groupName,
    const ItemKind kind,
    std::vector<std::wstring> availableGroups) {
    lastIntent_ = {ownerWindow, StateFromValues(title, note, textContent, groupName, kind), std::move(availableGroups)};
    hasIntent_ = true;

    auto state = lastIntent_.initialState;
    if (showHandler_) {
        if (!showHandler_(lastIntent_, state)) {
            return std::nullopt;
        }
    } else if (!RunNativeFavoriteEditDialog(lastIntent_, state)) {
        return std::nullopt;
    }

    return ResultFromState(state);
}

bool FavoriteEditDialog::HasIntent() const noexcept {
    return hasIntent_;
}

const FavoriteEditDialogIntent& FavoriteEditDialog::LastIntent() const noexcept {
    return lastIntent_;
}

FavoriteEditDialogState FavoriteEditDialog::StateFromValues(
    const std::wstring& title,
    const std::wstring& note,
    const std::wstring& textContent,
    const std::wstring& groupName,
    const ItemKind kind) {
    return FavoriteEditDialogState{title, note, textContent, groupName, kind};
}

FavoriteEditResult FavoriteEditDialog::ResultFromState(const FavoriteEditDialogState& state) {
    return FavoriteEditResult{state.title, state.note, state.textContent, state.groupName};
}

}  // namespace winclipboardx
