#include "ui/SettingsDialog.h"
#include "ui/DialogLayout.h"
#include "ui/UiLanguage.h"

#include <array>
#include <cwctype>
#include <utility>
#include <vector>

#include <commctrl.h>
#include <shlobj.h>

namespace winclipboardx {
namespace {

constexpr wchar_t kSettingsDialogClassName[] = L"WinClipboardX.SettingsDialog";
constexpr int kDialogWidth = 580;
constexpr int kLabelWidth = 150;
constexpr int kInputWidth = 330;
constexpr int kRowHeight = 28;
constexpr int kLeft = 32;
constexpr int kGap = 10;
constexpr int kCheckHeight = 24;
constexpr int kBrowseButtonWidth = 96;
constexpr const wchar_t* kLanguageValues[] = {L"system", L"en", L"zh-CN"};
constexpr const wchar_t* kAnchorValues[] = {
    L"bottom_right", L"bottom_left", L"top_right", L"top_left"};

enum SettingsDialogControlId : int {
    kDataRootEditId = 1000,
    kHotkeyEditId = 1001,
    kHistoryLimitEditId = 1002,
    kIgnoreDuplicatesId = 1003,
    kAutoFocusSearchId = 1004,
    kHideAfterPasteId = 1005,
    kPasteToTopId = 1006,
    kCompactListLayoutId = 1007,
    kShowListDetailsId = 1008,
    kTakeOverWinVId = 1009,
    kEnableImagePreviewId = 1011,
    kAutoHideOnFocusLossId = 1012,
    kBrowseDataRootId = 1013,
    kExportDirectoryEditId = 1014,
    kBrowseExportDirectoryId = 1015,
    kRequestDatabaseExportId = 1016,
    kClearHistoryNoneId = 1017,
    kClearHistoryAllId = 1018,
    kClearHistoryTextId = 1019,
    kClearHistoryImagesId = 1020,
    kRequestImageCleanupId = 1021,
    kLanguageId = 1023,
    kAnchorId = 1024,
    kTabsId = 1025,
    kOkButtonId = 1,
    kCancelButtonId = 2,
};

std::wstring Trimmed(const std::wstring& text) {
    std::size_t start = 0;
    while (start < text.size() && iswspace(text[start]) != 0) {
        ++start;
    }

    std::size_t end = text.size();
    while (end > start && iswspace(text[end - 1]) != 0) {
        --end;
    }

    return text.substr(start, end - start);
}

bool TryParseHistoryLimit(const std::wstring& text, unsigned int& value) {
    const auto trimmed = Trimmed(text);
    if (trimmed.empty()) {
        return false;
    }

    unsigned long long parsed = 0;
    for (const auto ch : trimmed) {
        if (ch < L'0' || ch > L'9') {
            return false;
        }

        parsed = (parsed * 10ULL) + static_cast<unsigned long long>(ch - L'0');
        if (parsed > 0xFFFFFFFFULL) {
            return false;
        }
    }

    value = static_cast<unsigned int>(parsed);
    return true;
}

struct NativeSettingsDialogContext {
    SettingsDialogState state{};
    bool accepted = false;
    HWND window = nullptr;
    HWND dataRootEdit = nullptr;
    const SettingsDialogPlatformHooks* platformHooks = nullptr;
    HWND hotkeyEdit = nullptr;
    HWND historyLimitEdit = nullptr;
    HWND ignoreDuplicates = nullptr;
    HWND autoFocusSearch = nullptr;
    HWND hideAfterPaste = nullptr;
    HWND pasteToTop = nullptr;
    HWND compactListLayout = nullptr;
    HWND showListDetails = nullptr;
    HWND takeOverWinV = nullptr;
    HWND enableImagePreview = nullptr;
    HWND autoHideOnFocusLoss = nullptr;
    HWND exportDirectoryEdit = nullptr;
    HWND requestDatabaseExport = nullptr;
    HWND clearHistoryNone = nullptr;
    HWND clearHistoryAll = nullptr;
    HWND clearHistoryText = nullptr;
    HWND clearHistoryImages = nullptr;
    HWND requestImageCleanup = nullptr;
    HWND language = nullptr;
    HWND anchor = nullptr;
    HWND tabs = nullptr;
    std::array<std::vector<HWND>, 3> pages;
};

void ShowSettingsPage(NativeSettingsDialogContext& context, int page) {
    for (int index = 0; index < static_cast<int>(context.pages.size()); ++index) {
        for (const auto control : context.pages[index])
            ::ShowWindow(control, index == page ? SW_SHOW : SW_HIDE);
    }
}

void SetCheckboxState(HWND control, bool checked) {
    ::SendMessageW(control, BM_SETCHECK, checked ? BST_CHECKED : BST_UNCHECKED, 0);
}

bool CheckboxState(HWND control) {
    return ::SendMessageW(control, BM_GETCHECK, 0, 0) == BST_CHECKED;
}

int CALLBACK BrowseForFolderCallback(HWND hwnd, UINT message, LPARAM, LPARAM userData) {
    if (message != BFFM_INITIALIZED) {
        return 0;
    }

    const auto* initialPath = reinterpret_cast<const std::wstring*>(userData);
    if (initialPath == nullptr || initialPath->empty()) {
        return 0;
    }

    ::SendMessageW(hwnd, BFFM_SETSELECTIONW, TRUE, reinterpret_cast<LPARAM>(initialPath->c_str()));
    return 0;
}

std::optional<std::wstring> BrowseForDataRootNative(const SettingsDialogFolderPickerRequest& request) {
    auto initialPath = Trimmed(request.initialPath);
    BROWSEINFOW browseInfo{};
    browseInfo.hwndOwner = request.ownerWindow;
    browseInfo.lpszTitle = request.title.empty() ? UiText(L"Choose WinClipboardX data directory", L"选择 WinClipboardX 数据目录") : request.title.c_str();
    browseInfo.ulFlags = BIF_RETURNONLYFSDIRS | BIF_USENEWUI;
    browseInfo.lpfn = BrowseForFolderCallback;
    browseInfo.lParam = reinterpret_cast<LPARAM>(&initialPath);

    const auto itemList = ::SHBrowseForFolderW(&browseInfo);
    if (itemList == nullptr) {
        return std::nullopt;
    }

    std::array<wchar_t, 32768> pathBuffer{};
    const auto success = ::SHGetPathFromIDListW(itemList, pathBuffer.data()) != FALSE;
    ::CoTaskMemFree(itemList);
    if (!success) {
        return std::nullopt;
    }

    return std::wstring(pathBuffer.data());
}

std::wstring ReadWindowTextValue(HWND control) {
    const auto length = ::GetWindowTextLengthW(control);
    std::wstring text(static_cast<size_t>(std::max(length, 0)) + 1, L'\0');
    const auto copied = ::GetWindowTextW(control, text.data(), static_cast<int>(text.size()));
    text.resize(static_cast<size_t>(std::max(copied, 0)));
    return text;
}

void ApplyContextToState(NativeSettingsDialogContext& context) {
    const auto languageIndex = ::SendMessageW(context.language, CB_GETCURSEL, 0, 0);
    if (languageIndex >= 0 && languageIndex < 3) context.state.uiLanguage = kLanguageValues[languageIndex];
    const auto anchorIndex = ::SendMessageW(context.anchor, CB_GETCURSEL, 0, 0);
    if (anchorIndex >= 0 && anchorIndex < 4) context.state.windowAnchorMode = kAnchorValues[anchorIndex];
    context.state.dataRootPath = ReadWindowTextValue(context.dataRootEdit);
    context.state.toggleHotkey = ReadWindowTextValue(context.hotkeyEdit);
    context.state.historyLimitText = ReadWindowTextValue(context.historyLimitEdit);
    context.state.ignoreDuplicates = CheckboxState(context.ignoreDuplicates);
    context.state.autoFocusSearch = CheckboxState(context.autoFocusSearch);
    context.state.hideAfterPaste = CheckboxState(context.hideAfterPaste);
    context.state.pasteToTop = CheckboxState(context.pasteToTop);
    context.state.compactListLayout = CheckboxState(context.compactListLayout);
    context.state.showListDetails = CheckboxState(context.showListDetails);
    context.state.takeOverWinV = CheckboxState(context.takeOverWinV);
    context.state.enableImagePreview = CheckboxState(context.enableImagePreview);
    context.state.autoHideOnFocusLoss = CheckboxState(context.autoHideOnFocusLoss);
    context.state.exportDirectoryPath = ReadWindowTextValue(context.exportDirectoryEdit);
    context.state.requestDatabaseExport = CheckboxState(context.requestDatabaseExport);
    if (CheckboxState(context.clearHistoryAll)) {
        context.state.historyClearScope = HistoryClearScope::All;
    } else if (CheckboxState(context.clearHistoryText)) {
        context.state.historyClearScope = HistoryClearScope::TextOnly;
    } else if (CheckboxState(context.clearHistoryImages)) {
        context.state.historyClearScope = HistoryClearScope::ImagesOnly;
    } else {
        context.state.historyClearScope = HistoryClearScope::None;
    }
    context.state.requestImageCleanup = CheckboxState(context.requestImageCleanup);
}

LRESULT CALLBACK SettingsDialogProcedure(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    auto* context = reinterpret_cast<NativeSettingsDialogContext*>(::GetWindowLongPtrW(hwnd, GWLP_USERDATA));

    if (message == WM_NCCREATE) {
        const auto* create = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        auto* createContext = reinterpret_cast<NativeSettingsDialogContext*>(create->lpCreateParams);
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
        case WM_NOTIFY:
            if (context != nullptr && lParam != 0 && reinterpret_cast<NMHDR*>(lParam)->hwndFrom == context->tabs &&
                reinterpret_cast<NMHDR*>(lParam)->code == TCN_SELCHANGE) {
                ShowSettingsPage(*context, TabCtrl_GetCurSel(context->tabs));
                return 0;
            }
            break;
        case WM_COMMAND:
            if (context == nullptr) {
                break;
            }

            switch (LOWORD(wParam)) {
                case kBrowseDataRootId: {
                    const SettingsDialogFolderPickerRequest request{
                        hwnd,
                        UiText(L"Choose WinClipboardX data directory", L"选择 WinClipboardX 数据目录"),
                        ReadWindowTextValue(context->dataRootEdit),
                    };
                    const auto selected = SettingsDialog::BrowseForDataRoot(
                        request,
                        context->platformHooks == nullptr ? SettingsDialogPlatformHooks{} : *context->platformHooks);
                    if (selected.has_value()) {
                        ::SetWindowTextW(context->dataRootEdit, selected->c_str());
                        context->state.dataRootPath = *selected;
                        ::SetFocus(context->dataRootEdit);
                    }
                    return 0;
                }
                case kBrowseExportDirectoryId: {
                    const SettingsDialogFolderPickerRequest request{
                        hwnd,
                        UiText(L"Choose database export directory", L"选择数据库导出目录"),
                        ReadWindowTextValue(context->exportDirectoryEdit),
                    };
                    const auto selected = SettingsDialog::BrowseForDataRoot(
                        request,
                        context->platformHooks == nullptr ? SettingsDialogPlatformHooks{} : *context->platformHooks);
                    if (selected.has_value()) {
                        ::SetWindowTextW(context->exportDirectoryEdit, selected->c_str());
                        context->state.exportDirectoryPath = *selected;
                        ::SetFocus(context->exportDirectoryEdit);
                    }
                    return 0;
                }
                case kOkButtonId: {
                    unsigned int limit = 0;
                    if (!TryParseHistoryLimit(ReadWindowTextValue(context->historyLimitEdit), limit)) {
                        TabCtrl_SetCurSel(context->tabs, 0);
                        ShowSettingsPage(*context, 0);
                        ::MessageBoxW(hwnd, UiText(L"Enter a whole number from 0 to 4294967295. Use 0 for unlimited history.",
                            L"请输入 0 到 4294967295 之间的整数，0 表示不限制历史条数。"),
                            UiText(L"History limit", L"历史记录上限"), MB_OK | MB_ICONINFORMATION);
                        ::SetFocus(context->historyLimitEdit);
                        ::SendMessageW(context->historyLimitEdit, EM_SETSEL, 0, -1);
                        return 0;
                    }
                    ApplyContextToState(*context);
                    context->accepted = true;
                    ::DestroyWindow(hwnd);
                    return 0;
                }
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

ATOM EnsureSettingsDialogClass(HINSTANCE instance) {
    WNDCLASSW windowClass{};
    windowClass.lpfnWndProc = SettingsDialogProcedure;
    windowClass.hInstance = instance;
    windowClass.lpszClassName = kSettingsDialogClassName;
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
    return ::CreateWindowExW(0, L"STATIC", text, WS_CHILD | WS_VISIBLE, x, y, width, kRowHeight,
                             parent, nullptr, instance, nullptr);
}

HWND CreateEdit(HINSTANCE instance, HWND parent, int controlId, const std::wstring& text, int x, int y, int width = kInputWidth) {
    return ::CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", text.c_str(),
                             WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL,
                             x, y, width, kRowHeight, parent,
                             reinterpret_cast<HMENU>(static_cast<INT_PTR>(controlId)), instance, nullptr);
}

HWND CreateCheckbox(HINSTANCE instance, HWND parent, int controlId, const wchar_t* text, int x, int y, bool checked) {
    auto hwnd = ::CreateWindowExW(0, L"BUTTON", text,
                                  WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTOCHECKBOX,
                                  x, y, kDialogWidth - (kLeft * 2), kCheckHeight, parent,
                                  reinterpret_cast<HMENU>(static_cast<INT_PTR>(controlId)), instance, nullptr);
    SetCheckboxState(hwnd, checked);
    return hwnd;
}

HWND CreateRadioButton(
    HINSTANCE instance,
    HWND parent,
    int controlId,
    const wchar_t* text,
    int x,
    int y,
    bool checked,
    bool startsGroup = false) {
    auto hwnd = ::CreateWindowExW(
        0,
        L"BUTTON",
        text,
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTORADIOBUTTON | (startsGroup ? WS_GROUP : 0),
        x,
        y,
        240,
        kCheckHeight,
        parent,
        reinterpret_cast<HMENU>(static_cast<INT_PTR>(controlId)),
        instance,
        nullptr);
    SetCheckboxState(hwnd, checked);
    return hwnd;
}

bool RunNativeSettingsDialog(const SettingsDialogShowRequest& request,
                             SettingsDialogState& state,
                             const SettingsDialogPlatformHooks& platformHooks) {
    auto instance = ::GetModuleHandleW(nullptr);
    if (instance == nullptr || EnsureSettingsDialogClass(instance) == 0) {
        return false;
    }

    NativeSettingsDialogContext context;
    context.state = state;
    context.platformHooks = &platformHooks;

    const auto window = ::CreateWindowExW(
        WS_EX_DLGMODALFRAME | WS_EX_CONTROLPARENT,
        kSettingsDialogClassName,
        request.title.c_str(),
        WS_CAPTION | WS_POPUP | WS_SYSMENU,
        CW_USEDEFAULT,
        CW_USEDEFAULT,
        kDialogWidth,
        1,
        request.ownerWindow,
        nullptr,
        instance,
        &context);
    if (window == nullptr) {
        return false;
    }
    ::SetWindowTextW(window, request.title.c_str());

    INITCOMMONCONTROLSEX controls{sizeof(controls), ICC_TAB_CLASSES};
    ::InitCommonControlsEx(&controls);
    context.tabs = ::CreateWindowExW(0, WC_TABCONTROLW, L"",
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_CLIPSIBLINGS | TCS_BUTTONS | TCS_FLATBUTTONS,
        16, 16, kDialogWidth - 32, 36, window,
        reinterpret_cast<HMENU>(static_cast<INT_PTR>(kTabsId)), instance, nullptr);
    if (context.tabs == nullptr) {
        ::DestroyWindow(window);
        return false;
    }
    const wchar_t* tabNames[] = {
        UiText(L"General", L"常规"), UiText(L"Appearance", L"外观"), UiText(L"Data", L"数据")};
    for (int index = 0; index < 3; ++index) {
        TCITEMW tab{};
        tab.mask = TCIF_TEXT;
        tab.pszText = const_cast<wchar_t*>(tabNames[index]);
        TabCtrl_InsertItem(context.tabs, index, &tab);
    }
    int page = 0;
    const auto add = [&context, &page](HWND control) {
        context.pages[page].push_back(control);
        return control;
    };
    const auto label = [&](const wchar_t* text, int y) {
        return add(CreateLabel(instance, window, text, kLeft, y, kDialogWidth - kLeft * 2));
    };
    const auto check = [&](int id, const wchar_t* text, int y, bool checked) {
        return add(CreateCheckbox(instance, window, id, text, kLeft, y, checked));
    };
    const auto button = [&](int id, const wchar_t* text, int x, int y, int width, DWORD style = BS_PUSHBUTTON) {
        return ::CreateWindowExW(0, L"BUTTON", text, WS_CHILD | WS_VISIBLE | WS_TABSTOP | style,
            x, y, width, 30, window, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), instance, nullptr);
    };
    const auto combo = [&](int id, int y, const wchar_t* const* values,
                           const wchar_t* const* names, int count, const std::wstring& selected) {
        const auto control = add(::CreateWindowExW(0, L"COMBOBOX", L"",
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_VSCROLL | CBS_DROPDOWNLIST,
            kLeft + kLabelWidth, y, kInputWidth, 180, window,
            reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), instance, nullptr));
        int selectedIndex = 0;
        for (int index = 0; index < count; ++index) {
            ::SendMessageW(control, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(names[index]));
            if (selected == values[index]) selectedIndex = index;
        }
        ::SendMessageW(control, CB_SETCURSEL, selectedIndex, 0);
        return control;
    };

    add(CreateLabel(instance, window, UiText(L"Language", L"界面语言"), kLeft, 68, kLabelWidth));
    const wchar_t* languageNames[] = {UiText(L"System default", L"跟随系统"), L"English", L"简体中文"};
    context.language = combo(kLanguageId, 64, kLanguageValues, languageNames, 3, state.uiLanguage);
    add(CreateLabel(instance, window, UiText(L"Toggle hotkey", L"唤出快捷键"), kLeft, 112, kLabelWidth));
    context.hotkeyEdit = add(CreateEdit(instance, window, kHotkeyEditId, state.toggleHotkey,
        kLeft + kLabelWidth, 108));
    add(CreateLabel(instance, window, UiText(L"History limit", L"历史记录上限"), kLeft, 156, kLabelWidth));
    context.historyLimitEdit = add(CreateEdit(instance, window, kHistoryLimitEditId, state.historyLimitText,
        kLeft + kLabelWidth, 152));
    label(UiText(L"0 keeps all history. Changes apply when you save.", L"0 表示保留全部历史记录，保存后生效。"), 190);
    context.ignoreDuplicates = check(kIgnoreDuplicatesId, UiText(L"Ignore recent duplicates", L"忽略近期重复内容"), 226, state.ignoreDuplicates);
    context.takeOverWinV = check(kTakeOverWinVId,
        UiText(L"Take over Win+V (disable system clipboard history)", L"接管 Win+V（关闭系统剪贴板历史记录）"), 254, state.takeOverWinV);
    context.autoFocusSearch = check(kAutoFocusSearchId, UiText(L"Focus search when opening", L"打开时自动聚焦搜索框"), 282, state.autoFocusSearch);
    context.hideAfterPaste = check(kHideAfterPasteId, UiText(L"Hide after paste", L"粘贴后隐藏窗口"), 310, state.hideAfterPaste);
    context.pasteToTop = check(kPasteToTopId, UiText(L"Move pasted history to top", L"粘贴后将记录移至顶部"), 338, state.pasteToTop);
    context.autoHideOnFocusLoss = check(kAutoHideOnFocusLossId,
        UiText(L"Hide when another window is activated", L"切换到其他窗口时自动隐藏"), 366, state.autoHideOnFocusLoss);

    page = 1;
    add(CreateLabel(instance, window, UiText(L"Popup position", L"弹窗位置"), kLeft, 68, kLabelWidth));
    const wchar_t* anchorNames[] = {
        UiText(L"Above left of pointer", L"鼠标左上方"), UiText(L"Above right of pointer", L"鼠标右上方"),
        UiText(L"Below left of pointer", L"鼠标左下方"), UiText(L"Below right of pointer", L"鼠标右下方")};
    context.anchor = combo(kAnchorId, 64, kAnchorValues, anchorNames, 4, state.windowAnchorMode);
    label(UiText(L"The popup stays inside the current screen.", L"弹窗会自动保持在当前屏幕范围内。"), 108);
    context.compactListLayout = check(kCompactListLayoutId, UiText(L"Compact list layout", L"紧凑列表布局"), 158, state.compactListLayout);
    context.showListDetails = check(kShowListDetailsId, UiText(L"Show item details", L"显示条目详情"), 192, state.showListDetails);
    context.enableImagePreview = check(kEnableImagePreviewId, UiText(L"Preview images and long text", L"预览图片和长文本"), 226, state.enableImagePreview);
    label(UiText(L"Arrow keys select · Enter pastes · Esc closes", L"方向键选择 · Enter 粘贴 · Esc 关闭"), 292);
    label(UiText(L"Ctrl+F searches · Tab switches lists", L"Ctrl+F 搜索 · Tab 切换列表"), 322);

    page = 2;
    label(UiText(L"Data directory", L"数据目录"), 64);
    const auto browseLeft = kDialogWidth - kLeft - kBrowseButtonWidth;
    context.dataRootEdit = add(CreateEdit(instance, window, kDataRootEditId, state.dataRootPath,
        kLeft, 92, browseLeft - kLeft - kGap));
    add(button(kBrowseDataRootId, UiText(L"Browse…", L"浏览…"), browseLeft, 91, kBrowseButtonWidth));
    label(UiText(L"Database export folder", L"数据库导出目录"), 138);
    context.exportDirectoryEdit = add(CreateEdit(instance, window, kExportDirectoryEditId, state.exportDirectoryPath,
        kLeft, 166, browseLeft - kLeft - kGap));
    add(button(kBrowseExportDirectoryId, UiText(L"Browse…", L"浏览…"), browseLeft, 165, kBrowseButtonWidth));
    context.requestDatabaseExport = check(kRequestDatabaseExportId,
        UiText(L"Export database on save", L"保存时导出数据库"), 204, state.requestDatabaseExport);
    label(UiText(L"Clear history on save", L"保存时清理历史记录"), 242);
    context.clearHistoryNone = add(CreateRadioButton(instance, window, kClearHistoryNoneId,
        UiText(L"Keep all history", L"保留全部记录"), kLeft, 272, state.historyClearScope == HistoryClearScope::None, true));
    context.clearHistoryAll = add(CreateRadioButton(instance, window, kClearHistoryAllId,
        UiText(L"Clear all history", L"清空全部历史记录"), kLeft + 260, 272, state.historyClearScope == HistoryClearScope::All));
    context.clearHistoryText = add(CreateRadioButton(instance, window, kClearHistoryTextId,
        UiText(L"Clear text history only", L"仅清空文本历史记录"), kLeft, 300, state.historyClearScope == HistoryClearScope::TextOnly));
    context.clearHistoryImages = add(CreateRadioButton(instance, window, kClearHistoryImagesId,
        UiText(L"Clear image history only", L"仅清空图片历史记录"), kLeft + 260, 300, state.historyClearScope == HistoryClearScope::ImagesOnly));
    context.requestImageCleanup = check(kRequestImageCleanupId,
        UiText(L"Clean invalid images and unused thumbnails", L"清理失效图片引用和无用缩略图"), 336, state.requestImageCleanup);

    button(kOkButtonId, UiText(L"Save", L"保存"), kDialogWidth - kLeft - 208, 460, 100, BS_DEFPUSHBUTTON);
    button(kCancelButtonId, UiText(L"Cancel", L"取消"), kDialogWidth - kLeft - 100, 460, 100);
    StyleDialogControls(window);
    ShowSettingsPage(context, 0);

    FitDialogToChildren(window, request.ownerWindow, 16);
    if (request.ownerWindow != nullptr && ::IsWindow(request.ownerWindow) != FALSE) {
        ::EnableWindow(request.ownerWindow, FALSE);
    }

    ::ShowWindow(window, SW_SHOW);
    ::UpdateWindow(window);
    ::SetFocus(context.language);

    MSG message{};
    while (::IsWindow(window) != FALSE && ::GetMessageW(&message, nullptr, 0, 0) > 0) {
        if (::IsDialogMessageW(window, &message) == FALSE) {
            ::TranslateMessage(&message);
            ::DispatchMessageW(&message);
        }
    }

    if (::IsWindow(window) != FALSE) ::DestroyWindow(window);
    if (message.message == WM_QUIT) ::PostQuitMessage(static_cast<int>(message.wParam));

    if (request.ownerWindow != nullptr && ::IsWindow(request.ownerWindow) != FALSE) {
        ::EnableWindow(request.ownerWindow, TRUE);
        ::SetActiveWindow(request.ownerWindow);
    }

    if (context.accepted) {
        state = context.state;
    }

    return context.accepted;
}

}  // namespace

SettingsDialog::SettingsDialog(ShowHandler showHandler, SettingsDialogPlatformHooks platformHooks)
    : showHandler_(std::move(showHandler)),
      platformHooks_(std::move(platformHooks)) {}

bool SettingsDialog::ShowModal(HWND ownerWindow, Settings& settings) {
    return ShowModal(ownerWindow, L"", settings);
}

bool SettingsDialog::ShowModal(HWND ownerWindow, std::wstring dataRootPath, Settings& settings) {
    auto initialState = StateFromSettings(settings);
    initialState.dataRootPath = dataRootPath;
    initialState.exportDirectoryPath = std::move(dataRootPath);
    lastIntent_ = SettingsDialogIntent{ownerWindow, std::move(initialState)};
    hasIntent_ = true;

    const SettingsDialogShowRequest request{
        ownerWindow,
        UiText(L"WinClipboardX Settings", L"WinClipboardX 设置"),
        lastIntent_.initialState,
    };
    platformState_.lastShowRequest = request;
    ++platformState_.showRequestCount;

    auto state = lastIntent_.initialState;
    bool accepted = false;
    if (showHandler_) {
        accepted = showHandler_(lastIntent_, state);
    } else if (platformHooks_.showDialog) {
        accepted = platformHooks_.showDialog(request, state);
    } else {
        accepted = RunNativeSettingsDialog(request, state, platformHooks_);
    }

    if (!accepted) {
        hasAcceptedState_ = false;
        ++platformState_.cancelledCount;
        return false;
    }

    ++platformState_.acceptedCount;
    hasAcceptedState_ = true;
    lastAcceptedState_ = state;
    settings = ApplyState(state, settings);
    return true;
}

bool SettingsDialog::HasIntent() const noexcept {
    return hasIntent_;
}

const SettingsDialogIntent& SettingsDialog::LastIntent() const noexcept {
    return lastIntent_;
}

bool SettingsDialog::HasAcceptedState() const noexcept {
    return hasAcceptedState_;
}

const SettingsDialogState& SettingsDialog::LastAcceptedState() const noexcept {
    return lastAcceptedState_;
}

const SettingsDialogPlatformState& SettingsDialog::PlatformState() const noexcept {
    return platformState_;
}

std::optional<std::wstring> SettingsDialog::BrowseForDataRoot(
    const SettingsDialogFolderPickerRequest& request,
    const SettingsDialogPlatformHooks& platformHooks) {
    if (platformHooks.pickFolder) {
        return platformHooks.pickFolder(request);
    }

    return BrowseForDataRootNative(request);
}

SettingsDialogState SettingsDialog::StateFromSettings(const Settings& settings) {
    SettingsDialogState state;
    state.uiLanguage = NormalizeUiLanguage(settings.uiLanguage);
    state.dataRootPath = L"";
    state.toggleHotkey = settings.toggleHotkey;
    state.historyLimitText = std::to_wstring(settings.historyLimit);
    state.ignoreDuplicates = settings.ignoreDuplicates;
    state.autoFocusSearch = settings.autoFocusSearch;
    state.hideAfterPaste = settings.hideAfterPaste;
    state.pasteToTop = settings.pasteToTop;
    state.compactListLayout = settings.compactListLayout;
    state.showListDetails = settings.showListDetails;
    state.takeOverWinV = Settings::IsWinVHotkey(settings.toggleHotkey);
    state.windowAnchorMode = settings.windowAnchorMode;
    state.enableImagePreview = settings.enableImagePreview;
    state.systemWinVDisabledByApp = settings.systemWinVDisabledByApp;
    state.autoHideOnFocusLoss = settings.autoHideOnFocusLoss;
    state.requestDatabaseExport = false;
    state.exportDirectoryPath = L"";
    state.historyClearScope = HistoryClearScope::None;
    state.requestImageCleanup = false;
    return state;
}

Settings SettingsDialog::ApplyState(const SettingsDialogState& state, const Settings& baseSettings) {
    Settings settings = baseSettings;

    const auto hotkey = Trimmed(state.toggleHotkey);
    if (state.takeOverWinV) {
        settings.toggleHotkey = L"Win+V";
    } else if (!hotkey.empty()) {
        settings.toggleHotkey = hotkey;
    }

    unsigned int historyLimit = 0;
    if (TryParseHistoryLimit(state.historyLimitText, historyLimit)) {
        settings.historyLimit = historyLimit;
    }

    settings.uiLanguage = NormalizeUiLanguage(state.uiLanguage);
    settings.ignoreDuplicates = state.ignoreDuplicates;
    settings.autoFocusSearch = state.autoFocusSearch;
    settings.hideAfterPaste = state.hideAfterPaste;
    settings.pasteToTop = state.pasteToTop;
    settings.compactListLayout = state.compactListLayout;
    settings.showListDetails = state.showListDetails;
    if (!Trimmed(state.windowAnchorMode).empty()) {
        settings.windowAnchorMode = Trimmed(state.windowAnchorMode);
    }
    settings.enableImagePreview = state.enableImagePreview;
    settings.systemWinVDisabledByApp = state.systemWinVDisabledByApp;
    settings.autoHideOnFocusLoss = state.autoHideOnFocusLoss;
    return settings;
}

}  // namespace winclipboardx
