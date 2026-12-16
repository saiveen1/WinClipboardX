#include "ui/MainWindow.h"

#include <algorithm>
#include <chrono>
#include <ctime>
#include <deque>
#include <filesystem>
#include <exception>
#include <memory>
#include <new>
#include <string>
#include <unordered_map>
#include <utility>

#include <commctrl.h>

#include "ui/FavoriteEditDialog.h"
#include "ui/PreviewWindow.h"
#include "platform/AppIcon.h"
#include "ui/UiLanguage.h"

namespace winclipboardx {
namespace {

constexpr int kSearchControlId = 1001;
constexpr int kListControlId = 1002;
constexpr int kControlMargin = 14;
constexpr int kControlGap = 12;
constexpr int kSearchHeight = 40;
constexpr int kSearchInset = 10;
constexpr int kTitleBarHeight = 92;
constexpr int kHeaderChipTop = 50;
constexpr int kHeaderChipHeight = 28;
constexpr int kHeaderChipGap = 4;
constexpr int kHeaderTabWidth = 78;
constexpr int kFavoriteToolbarChipWidth = 48;
constexpr int kRowOuterPadding = 6;
constexpr int kRowInnerPadding = 10;
constexpr int kDefaultRowMetricHeight = 64;
constexpr int kFavoriteDetailedRowMetricHeight = 92;
constexpr int kFavoriteCompactRowMetricHeight = 68;
constexpr int kDefaultPreviewImageSize = 40;
constexpr int kFavoriteCompactPreviewImageSize = 40;
constexpr int kRowMetricImageWidth = 1;
constexpr int kRowActionTopInset = 10;
constexpr int kRowActionRightInset = 10;
constexpr int kRowActionButtonWidth = 34;
constexpr int kRowActionButtonHeight = 22;
constexpr int kRowActionButtonGap = 6;
constexpr int kPopupCursorGap = 12;
constexpr UINT kExecutePendingPasteMessage = WM_APP + 37;
constexpr UINT kDispatchSearchMessage = WM_APP + 38;
constexpr UINT kSearchBurstWindowMillis = 120;
constexpr UINT kMinSearchDelayMillis = 50;
constexpr size_t kDisplayTextLimit = 512;
ULONGLONG SearchTimerMillis() {
    using namespace std::chrono;
    return static_cast<ULONGLONG>(duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
}

const wchar_t* DataBusyText() { return UiText(L"Clipboard data is busy. Please try again.", L"剪贴板数据正在处理中，请稍后重试。"); }
const wchar_t* HistoryLoadErrorText() { return UiText(L"Loading failed. F5 or reopen to retry.", L"加载失败，按 F5 或重新打开后重试。"); }
constexpr UINT kFavoriteGroupMenuAllId = 4100;
constexpr UINT kFavoriteGroupMenuBaseId = 4110;
constexpr UINT kFavoriteSortUpdatedMenuId = 4201;
constexpr UINT kFavoriteSortUsedMenuId = 4202;
constexpr UINT kHistoryFirstContextMenuId = 4301;
constexpr UINT kHistoryLastContextMenuId = 4302;
constexpr COLORREF kWindowBackground = RGB(246, 248, 252);
constexpr COLORREF kTitleBackground = RGB(246, 248, 252);
constexpr COLORREF kTitleForeground = RGB(25, 34, 51);
constexpr COLORREF kSubtitleForeground = RGB(98, 112, 132);
constexpr COLORREF kHeaderChipSurface = RGB(246, 248, 252);
constexpr COLORREF kHeaderChipBorder = RGB(246, 248, 252);
constexpr COLORREF kHeaderChipSelectedSurface = RGB(37, 99, 235);
constexpr COLORREF kHeaderChipSelectedBorder = RGB(37, 99, 235);
constexpr COLORREF kHeaderChipSelectedText = RGB(255, 255, 255);
constexpr COLORREF kHeaderChipText = RGB(78, 91, 112);
constexpr COLORREF kListSurface = RGB(240, 244, 249);
constexpr COLORREF kRowSurface = RGB(255, 255, 255);
constexpr COLORREF kRowBorder = RGB(232, 237, 244);
constexpr COLORREF kRowSelectedSurface = RGB(235, 242, 255);
constexpr COLORREF kRowSelectedBorder = RGB(159, 188, 246);
constexpr COLORREF kRowPrimaryText = RGB(25, 34, 51);
constexpr COLORREF kRowSecondaryText = RGB(98, 112, 132);
constexpr COLORREF kRowActionSurface = RGB(247, 249, 252);
constexpr COLORREF kRowActionBorder = RGB(226, 232, 241);
constexpr COLORREF kRowActionHoverSurface = RGB(232, 240, 255);
constexpr COLORREF kRowActionHoverBorder = RGB(129, 169, 235);
constexpr COLORREF kRowActionActiveSurface = RGB(214, 229, 255);
constexpr COLORREF kRowActionActiveBorder = RGB(88, 132, 214);
constexpr COLORREF kRowActionText = RGB(58, 75, 104);
constexpr COLORREF kPreviewTileBackground = RGB(234, 239, 246);
constexpr COLORREF kPreviewTileBorder = RGB(201, 211, 225);
constexpr COLORREF kPreviewPlaceholderText = RGB(86, 99, 118);

enum class HeaderAction {
    None,
    ShowHistory,
    ShowImages,
    ShowFavorites,
};

enum class FavoriteToolbarAction {
    None,
    OpenGroupMenu,
    OpenSortMenu,
};

enum class RowAction {
    None = 0,
    ToggleFavorite = 1,
    TogglePin = 2,
    DeleteHistory = 3,
    EditFavorite = 4,
    DeleteFavorite = 5,
    ShowHistoryContext = 6,
};

struct HeaderLayout {
    RECT historyTab{};
    RECT imagesTab{};
    RECT favoritesTab{};
};

struct FavoriteToolbarLayout {
    RECT groupFilterChip{};
    RECT sortChip{};
    bool visible = false;
};

struct RowActionButton {
    RowAction action = RowAction::None;
    RECT bounds{};
    const wchar_t* label = L"";
    bool active = false;
};

long long CurrentUnixTimestampMillis() {
    const auto now = std::chrono::system_clock::now().time_since_epoch();
    return std::chrono::duration_cast<std::chrono::milliseconds>(now).count();
}

HFONT TitleFont() {
    static HFONT font = ::CreateFontW(
        -18, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
        CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
    return font;
}

HFONT BodyFont() {
    static HFONT font = ::CreateFontW(
        -15, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
        CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
    return font;
}

HFONT ItemTitleFont() {
    static HFONT font = ::CreateFontW(
        -15, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
        CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
    return font;
}

HFONT ItemMetaFont() {
    static HFONT font = ::CreateFontW(
        -14, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
        CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
    return font;
}

std::wstring ExtractFileName(const std::wstring& pathText) {
    if (pathText.empty()) {
        return L"";
    }

    const std::filesystem::path path(pathText);
    const auto filename = path.filename().wstring();
    return filename.empty() ? pathText : filename;
}

std::wstring CollapsePreviewText(const std::wstring& text) {
    std::wstring value = text.substr(0, kDisplayTextLimit);
    value.erase(std::remove(value.begin(), value.end(), L'\r'), value.end());
    const auto newLine = value.find(L'\n');
    if (newLine != std::wstring::npos) {
        value.resize(newLine);
    }

    const auto firstNonSpace = value.find_first_not_of(L" \t");
    if (firstNonSpace == std::wstring::npos) {
        return L"";
    }

    value.erase(0, firstNonSpace);
    while (!value.empty() && (value.back() == L' ' || value.back() == L'\t')) {
        value.pop_back();
    }

    return value;
}

std::wstring CollapseSearchContext(const std::wstring& text) {
    std::wstring context;
    context.reserve(std::min(text.size(), kDisplayTextLimit));
    bool spacePending = false;
    for (const auto character : text) {
        if (character == L'\r' || character == L'\n' || character == L'\t' ||
            character == L' ' || character == 0x3000) {
            spacePending = !context.empty();
            continue;
        }
        if (spacePending && context.size() < kDisplayTextLimit) context.push_back(L' ');
        spacePending = false;
        if (context.size() >= kDisplayTextLimit) break;
        context.push_back(character);
    }
    // Keep UTF-16 truncation from leaving a dangling high surrogate.
    if (!context.empty() && context.back() >= 0xD800 && context.back() <= 0xDBFF) context.pop_back();
    return context;
}

RECT FitRectWithPadding(const RECT& bounds, const int sourceWidth, const int sourceHeight, const int padding = 0) {
    RECT fitted = bounds;
    ::InflateRect(&fitted, -padding, -padding);
    if (sourceWidth <= 0 || sourceHeight <= 0 || fitted.right <= fitted.left || fitted.bottom <= fitted.top) {
        return fitted;
    }

    const auto targetWidth = fitted.right - fitted.left;
    const auto targetHeight = fitted.bottom - fitted.top;
    const auto widthScale = static_cast<double>(targetWidth) / static_cast<double>(sourceWidth);
    const auto heightScale = static_cast<double>(targetHeight) / static_cast<double>(sourceHeight);
    const auto scale = std::min(widthScale, heightScale);
    const auto drawWidth = std::max(1, static_cast<int>(static_cast<double>(sourceWidth) * scale));
    const auto drawHeight = std::max(1, static_cast<int>(static_cast<double>(sourceHeight) * scale));
    const auto originX = fitted.left + ((targetWidth - drawWidth) / 2);
    const auto originY = fitted.top + ((targetHeight - drawHeight) / 2);
    return RECT{originX, originY, originX + drawWidth, originY + drawHeight};
}

void FillRoundedRect(HDC deviceContext, const RECT& rect, const COLORREF fillColor, const COLORREF borderColor) {
    const auto brush = ::CreateSolidBrush(fillColor);
    const auto pen = ::CreatePen(PS_SOLID, 1, borderColor);
    const auto oldBrush = static_cast<HBRUSH>(::SelectObject(deviceContext, brush));
    const auto oldPen = static_cast<HPEN>(::SelectObject(deviceContext, pen));
    ::RoundRect(deviceContext, rect.left, rect.top, rect.right, rect.bottom, 18, 18);
    ::SelectObject(deviceContext, oldBrush);
    ::SelectObject(deviceContext, oldPen);
    ::DeleteObject(brush);
    ::DeleteObject(pen);
}

bool DrawFallbackImageIntoRect(HDC deviceContext,
                               const RECT& bounds,
                               const std::wstring& preferredPath,
                               const std::wstring& fallbackPath,
                               const std::wstring& imageStoreRoot,
                               HWND notifyWindow,
                               ULONG_PTR client) {
    const auto image = AsyncImageCache::Shared().Request(
        {preferredPath, fallbackPath, imageStoreRoot,
         static_cast<int>(bounds.right - bounds.left), static_cast<int>(bounds.bottom - bounds.top), kRowSurface},
        notifyWindow, client);
    if (!image) return false;
    const auto target = FitRectWithPadding(bounds, image->width, image->height, 6);
    image->Draw(deviceContext, target);
    return true;
}

void DrawPreviewPlaceholder(HDC deviceContext, RECT bounds, const std::wstring& label) {
    FillRoundedRect(deviceContext, bounds, kPreviewTileBackground, kPreviewTileBorder);

    ::SetBkMode(deviceContext, TRANSPARENT);
    ::SetTextColor(deviceContext, kPreviewPlaceholderText);
    const auto oldFont = ::SelectObject(deviceContext, ItemTitleFont());

    RECT textRect = bounds;
    textRect.left += 10;
    textRect.right -= 10;
    textRect.top += 14;
    textRect.bottom = textRect.top + 22;
    ::DrawTextW(deviceContext, L"IMG", -1, &textRect, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

    ::SelectObject(deviceContext, ItemMetaFont());
    textRect = bounds;
    textRect.left += 10;
    textRect.right -= 10;
    textRect.bottom -= 12;
    textRect.top = textRect.bottom - 32;
    ::DrawTextW(deviceContext, label.c_str(), -1, &textRect, DT_CENTER | DT_WORDBREAK | DT_END_ELLIPSIS);

    ::SelectObject(deviceContext, oldFont);
}

void ApplyControlFont(HWND control) {
    if (control != nullptr) {
        ::SendMessageW(control, WM_SETFONT, reinterpret_cast<WPARAM>(BodyFont()), TRUE);
    }
}

HeaderLayout BuildHeaderLayout(const RECT& clientRect) {
    HeaderLayout layout;
    const auto chipBottom = kHeaderChipTop + kHeaderChipHeight;

    layout.historyTab = RECT{
        kControlMargin,
        kHeaderChipTop,
        kControlMargin + kHeaderTabWidth,
        chipBottom,
    };
    layout.imagesTab = RECT{
        layout.historyTab.right + kHeaderChipGap,
        kHeaderChipTop,
        layout.historyTab.right + kHeaderChipGap + kHeaderTabWidth,
        chipBottom,
    };
    layout.favoritesTab = RECT{
        layout.imagesTab.right + kHeaderChipGap,
        kHeaderChipTop,
        layout.imagesTab.right + kHeaderChipGap + kHeaderTabWidth,
        chipBottom,
    };
    return layout;
}

FavoriteToolbarLayout BuildFavoriteToolbarLayout(const RECT& clientRect,
                                                 const HeaderLayout& headerLayout,
                                                 const bool visible,
                                                 const bool showGroupChip) {
    FavoriteToolbarLayout layout;
    if (!visible) {
        return layout;
    }

    const auto left = headerLayout.favoritesTab.right + kHeaderChipGap;
    const auto right = clientRect.right - kControlMargin;
    if (right - left < kFavoriteToolbarChipWidth) {
        return layout;
    }

    layout.sortChip = RECT{
        right - kFavoriteToolbarChipWidth,
        kHeaderChipTop,
        right,
        kHeaderChipTop + kHeaderChipHeight,
    };
    if (showGroupChip) {
        const auto requiredWidth = (kFavoriteToolbarChipWidth * 2) + kHeaderChipGap;
        if (right - left >= requiredWidth) {
            layout.groupFilterChip = RECT{
                layout.sortChip.left - kHeaderChipGap - kFavoriteToolbarChipWidth,
                kHeaderChipTop,
                layout.sortChip.left - kHeaderChipGap,
                kHeaderChipTop + kHeaderChipHeight,
            };
        }
    }
    layout.visible = true;
    return layout;
}

RECT HistoryContextBackRect(const RECT& clientRect) {
    const auto left = BuildHeaderLayout(clientRect).favoritesTab.right + kHeaderChipGap;
    const auto right = clientRect.right - kControlMargin;
    if (right - left < 56) return RECT{right - 60, 6, right, 34};
    return RECT{left, kHeaderChipTop, right,
                kHeaderChipTop + kHeaderChipHeight};
}

bool PointInBounds(const RECT& bounds, const POINT& point) {
    return point.x >= bounds.left && point.x < bounds.right &&
           point.y >= bounds.top && point.y < bounds.bottom;
}

const wchar_t* PopupTabLabel(const PopupTab tab) {
    switch (tab) {
        case PopupTab::History:
            return UiText(L"History", L"历史");
        case PopupTab::Images:
            return UiText(L"Images", L"图片");
        case PopupTab::Favorites:
            return UiText(L"Favorites", L"收藏");
        default:
            return UiText(L"History", L"历史");
    }
}

bool ShouldShowFavoriteGroupChip(const MainWindowContentModel* contentModel) {
    return contentModel && !contentModel->AvailableFavoriteGroups().empty();
}

const wchar_t* FavoriteGroupChipLabel(const MainWindowContentModel*) {
    return UiText(L"Group", L"分组");
}

const wchar_t* FavoriteSortChipLabel(const MainWindowContentModel*) {
    return UiText(L"Sort", L"排序");
}

PopupTab StepPopupTab(const PopupTab tab, const bool reverse = false) {
    if (reverse) {
        switch (tab) {
            case PopupTab::History:
                return PopupTab::Images;
            case PopupTab::Favorites:
                return PopupTab::History;
            case PopupTab::Images:
            default:
                return PopupTab::Favorites;
        }
    }

    switch (tab) {
        case PopupTab::History:
            return PopupTab::Favorites;
        case PopupTab::Favorites:
            return PopupTab::Images;
        case PopupTab::Images:
        default:
            return PopupTab::History;
    }
}

int ClampPositive(const int value, const int fallback) {
    return value > 0 ? value : fallback;
}

std::wstring NormalizeAnchorMode(std::wstring value) {
    std::transform(
        value.begin(),
        value.end(),
        value.begin(),
        [](const wchar_t ch) { return static_cast<wchar_t>(std::towlower(ch)); });
    return value;
}

HeaderAction ResolveHeaderAction(const HeaderLayout& layout, const POINT& point, const PopupTab activeTab) {
    if (PointInBounds(layout.historyTab, point) && activeTab != PopupTab::History) {
        return HeaderAction::ShowHistory;
    }
    if (PointInBounds(layout.imagesTab, point) && activeTab != PopupTab::Images) {
        return HeaderAction::ShowImages;
    }
    if (PointInBounds(layout.favoritesTab, point) && activeTab != PopupTab::Favorites) {
        return HeaderAction::ShowFavorites;
    }
    return HeaderAction::None;
}

FavoriteToolbarAction ResolveFavoriteToolbarAction(const FavoriteToolbarLayout& layout, const POINT& point) {
    if (!layout.visible) {
        return FavoriteToolbarAction::None;
    }
    if (layout.groupFilterChip.right > layout.groupFilterChip.left && PointInBounds(layout.groupFilterChip, point)) {
        return FavoriteToolbarAction::OpenGroupMenu;
    }
    if (PointInBounds(layout.sortChip, point)) {
        return FavoriteToolbarAction::OpenSortMenu;
    }
    return FavoriteToolbarAction::None;
}

LRESULT CALLBACK MainWindowSubclassProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam,
                                        UINT_PTR, DWORD_PTR refData) {
    auto* window = reinterpret_cast<MainWindow*>(refData);
    if (window == nullptr) {
        return DefSubclassProc(hwnd, message, wParam, lParam);
    }

    switch (message) {
        case WM_NCDESTROY:
            window->OnNativeWindowDestroyed();
            return DefSubclassProc(hwnd, message, wParam, lParam);
        case WM_ERASEBKGND:
            return 1;
        case WM_CTLCOLOREDIT:
            ::SetTextColor(reinterpret_cast<HDC>(wParam), kRowPrimaryText);
            ::SetBkColor(reinterpret_cast<HDC>(wParam), RGB(255, 255, 255));
            return reinterpret_cast<LRESULT>(::GetStockObject(WHITE_BRUSH));
        case WM_COMMAND:
            if (LOWORD(wParam) == kSearchControlId &&
                (HIWORD(wParam) == EN_SETFOCUS || HIWORD(wParam) == EN_KILLFOCUS)) {
                RECT searchFrame{kControlMargin, kTitleBarHeight + kControlGap, 0,
                    kTitleBarHeight + kControlGap + kSearchHeight};
                RECT client{}; ::GetClientRect(hwnd, &client);
                searchFrame.right = client.right - kControlMargin;
                ::InvalidateRect(hwnd, &searchFrame, FALSE);
            }
            return DefSubclassProc(hwnd, message, wParam, lParam);
        case WM_NOTIFY: {
            if (window->HandleListDataNotification(lParam)) {
                return 0;
            }
            const auto handled = window->HandleCustomDrawNotification(lParam);
            if (handled.has_value()) {
                return *handled;
            }
            return DefSubclassProc(hwnd, message, wParam, lParam);
        }
        case WM_NCHITTEST: {
            auto result = DefSubclassProc(hwnd, message, wParam, lParam);
            if (result != HTCLIENT) {
                return result;
            }

            POINT point{
                static_cast<LONG>(static_cast<SHORT>(LOWORD(lParam))),
                static_cast<LONG>(static_cast<SHORT>(HIWORD(lParam)))
            };
            ::ScreenToClient(hwnd, &point);
            RECT client{};
            ::GetClientRect(hwnd, &client);
            const auto headerLayout = BuildHeaderLayout(client);
            if (ResolveHeaderAction(headerLayout, point, window->State().ActiveTab()) != HeaderAction::None) {
                return HTCLIENT;
            }
            if (window->ContentModel() && window->ContentModel()->InHistoryContext() &&
                PointInBounds(HistoryContextBackRect(client), point)) return HTCLIENT;
            if (ResolveFavoriteToolbarAction(
                    BuildFavoriteToolbarLayout(
                        client,
                        headerLayout,
                        window->State().ActiveTab() == PopupTab::Favorites,
                        ShouldShowFavoriteGroupChip(window->ContentModel())),
                    point) != FavoriteToolbarAction::None) {
                return HTCLIENT;
            }
            if (point.y >= 0 && point.y < kTitleBarHeight) {
                return HTCAPTION;
            }

            return result;
        }
        case WM_LBUTTONUP: {
            POINT point{
                static_cast<LONG>(static_cast<SHORT>(LOWORD(lParam))),
                static_cast<LONG>(static_cast<SHORT>(HIWORD(lParam)))
            };
            if (window->RoutePointerUp(point, CurrentUnixTimestampMillis())) {
                return 0;
            }
            return DefSubclassProc(hwnd, message, wParam, lParam);
        }
        case WM_ACTIVATE:
            if (LOWORD(wParam) == WA_INACTIVE && window->AutoHideOnFocusLossEnabled()) {
                window->HidePopup();
                return 0;
            }
            return DefSubclassProc(hwnd, message, wParam, lParam);
        case WM_ACTIVATEAPP:
            if (wParam == FALSE && window->AutoHideOnFocusLossEnabled()) {
                window->HidePopup();
                return 0;
            }
            return DefSubclassProc(hwnd, message, wParam, lParam);
        case WM_WINDOWPOSCHANGED:
            window->SyncPreviewWindow();
            return DefSubclassProc(hwnd, message, wParam, lParam);
        case WM_SIZE:
            window->LayoutChildControls();
            return DefSubclassProc(hwnd, message, wParam, lParam);
        case MainWindow::kContentReadyMessage:
            if (window->ContentModel()) window->ContentModel()->DrainAsyncResults();
            return 0;
        case kAsyncImageReadyMessage:
            window->OnAsyncImageReady(static_cast<ULONG_PTR>(wParam));
            return 0;
        case kDispatchSearchMessage:
            window->DispatchScheduledSearch(false);
            return 0;
        case WM_TIMER:
            if (wParam == MainWindow::kSearchDebounceTimer) {
                window->DispatchScheduledSearch(true);
                return 0;
            }
            return DefSubclassProc(hwnd, message, wParam, lParam);
        case kExecutePendingPasteMessage:
            window->ExecutePendingPaste();
            return 0;
        case WM_PRINTCLIENT:
        case WM_PAINT: {
            PAINTSTRUCT paint{};
            const auto dc = message == WM_PAINT ? ::BeginPaint(hwnd, &paint) : reinterpret_cast<HDC>(wParam);
            RECT client{};
            ::GetClientRect(hwnd, &client);

            auto bgBrush = ::CreateSolidBrush(kWindowBackground);
            ::FillRect(dc, &client, bgBrush);
            ::DeleteObject(bgBrush);

            RECT titleRect = client;
            titleRect.bottom = kTitleBarHeight;
            auto titleBrush = ::CreateSolidBrush(kTitleBackground);
            ::FillRect(dc, &titleRect, titleBrush);
            ::DeleteObject(titleBrush);

            ::SetBkMode(dc, TRANSPARENT);
            ::SetTextColor(dc, kTitleForeground);
            auto oldFont = ::SelectObject(dc, TitleFont());

            RECT textRect = titleRect;
            textRect.left += kControlMargin + 32;
            textRect.right -= kControlMargin;
            textRect.top += 9;
            ::DrawIconEx(dc, kControlMargin, 10, LoadApplicationIcon(true), 24, 24, 0, nullptr, DI_NORMAL);
            ::DrawTextW(dc, L"WinClipboardX", -1, &textRect, DT_LEFT | DT_TOP | DT_SINGLELINE | DT_END_ELLIPSIS);

            ::SetTextColor(dc, kSubtitleForeground);
            ::SelectObject(dc, BodyFont());
            const bool context = window->ContentModel() && window->ContentModel()->InHistoryContext();
            const std::wstring subtitle = !window->ActivityText().empty() ? window->ActivityText() : context
                ? (window->ContentModel()->Request().historySortMode == HistorySortMode::FirstCaptured
                    ? UiText(L"First capture · Newest first · Esc to return", L"首次记录附近 · 新 → 旧 · Esc 返回") : UiText(L"Latest activity · Newest first · Esc to return", L"最近活动附近 · 新 → 旧 · Esc 返回"))
                : std::to_wstring(window->ListAdapter().RowCount()) + UiText(L" items  ·  Enter to paste  ·  Ctrl+F to search", L" 条记录  ·  Enter 粘贴  ·  Ctrl+F 搜索");
            RECT subtitleRect = titleRect;
            subtitleRect.left += kControlMargin;
            subtitleRect.right -= kControlMargin;
            subtitleRect.top += 32;
            ::SelectObject(dc, ItemMetaFont());
            ::DrawTextW(dc, subtitle.c_str(), -1, &subtitleRect, DT_LEFT | DT_TOP | DT_SINGLELINE | DT_END_ELLIPSIS);

            const auto headerLayout = BuildHeaderLayout(client);
            const auto drawChip = [dc](const RECT& bounds, const wchar_t* label, const bool selected) {
                FillRoundedRect(
                    dc,
                    bounds,
                    selected ? kHeaderChipSelectedSurface : kHeaderChipSurface,
                    selected ? kHeaderChipSelectedBorder : kHeaderChipBorder);
                ::SetBkMode(dc, TRANSPARENT);
                ::SetTextColor(dc, selected ? kHeaderChipSelectedText : kHeaderChipText);
                const auto oldChipFont = ::SelectObject(dc, ItemMetaFont());
                RECT textRect = bounds;
                ::DrawTextW(dc, label, -1, &textRect, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
                ::SelectObject(dc, oldChipFont);
            };

            drawChip(headerLayout.historyTab, UiText(L"History", L"历史"), window->State().ActiveTab() == PopupTab::History);
            drawChip(headerLayout.imagesTab, UiText(L"Images", L"图片"), window->State().ActiveTab() == PopupTab::Images);
            drawChip(headerLayout.favoritesTab, UiText(L"Favorites", L"收藏"), window->State().ActiveTab() == PopupTab::Favorites);
            if (context) drawChip(HistoryContextBackRect(client), UiText(L"Back", L"返回"), false);
            if (window->State().ActiveTab() == PopupTab::Favorites) {
                const auto showGroupChip = ShouldShowFavoriteGroupChip(window->ContentModel());
                const auto toolbarLayout = BuildFavoriteToolbarLayout(client, headerLayout, true, showGroupChip);
                if (toolbarLayout.visible) {
                    const auto groupActive =
                        window->ContentModel() != nullptr && !window->ContentModel()->FavoriteGroupFilter().empty();
                    const auto sortActive =
                        window->ContentModel() != nullptr &&
                        window->ContentModel()->FavoriteSortModeSelection() == FavoriteSortMode::RecentlyUsed;
                    if (toolbarLayout.groupFilterChip.right > toolbarLayout.groupFilterChip.left) {
                        drawChip(toolbarLayout.groupFilterChip, FavoriteGroupChipLabel(window->ContentModel()), groupActive);
                    }
                    drawChip(toolbarLayout.sortChip, FavoriteSortChipLabel(window->ContentModel()), sortActive);
                }
            }
            RECT searchFrame{kControlMargin, kTitleBarHeight + kControlGap,
                client.right - kControlMargin, kTitleBarHeight + kControlGap + kSearchHeight};
            FillRoundedRect(dc, searchFrame, RGB(255, 255, 255),
                ::GetFocus() == ::GetDlgItem(hwnd, kSearchControlId) ? RGB(37, 99, 235) : RGB(213, 222, 234));
            ::SelectObject(dc, oldFont);
            if (message == WM_PAINT) ::EndPaint(hwnd, &paint);
            return 0;
        }
        default:
            return DefSubclassProc(hwnd, message, wParam, lParam);
    }
}

ATOM RegisterClassFromRequest(const MainWindowClassRequest& request) {
    WNDCLASSW windowClass{};
    windowClass.style = request.style;
    windowClass.lpfnWndProc = request.windowProcedure != nullptr ? request.windowProcedure : DefWindowProcW;
    windowClass.hInstance = request.instance;
    windowClass.hIcon = LoadApplicationIcon(false);
    windowClass.lpszClassName = request.className.c_str();

    ::SetLastError(ERROR_SUCCESS);
    const auto registeredClass = ::RegisterClassW(&windowClass);
    if (registeredClass != 0) {
        return registeredClass;
    }

    return ::GetLastError() == ERROR_CLASS_ALREADY_EXISTS ? static_cast<ATOM>(1) : 0;
}

HWND CreateWindowFromRequest(const MainWindowCreateRequest& request) {
    const auto window = ::CreateWindowExW(request.exStyle, request.className.c_str(), request.windowTitle.c_str(),
                             request.style, request.x, request.y, request.width, request.height, nullptr,
                             nullptr, request.instance, nullptr);
    if (window != nullptr) {
        ::SendMessageW(window, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(LoadApplicationIcon(true)));
    }
    return window;
}

HWND CreateChildControlFromRequest(const MainWindowChildControlRequest& request) {
    return ::CreateWindowExW(request.exStyle, request.className.c_str(), request.windowText.c_str(),
                             request.style, request.x, request.y, request.width, request.height,
                             request.parent, reinterpret_cast<HMENU>(static_cast<INT_PTR>(request.controlId)),
                             request.instance, nullptr);
}

void ApplyVisibilityRequest(const MainWindowVisibilityRequest& request) {
    if (request.window == nullptr) {
        return;
    }

    // Do not show the popup at its old position before moving to the new anchor.
    ::SetWindowPos(request.window, request.insertAfter, request.x, request.y, request.width,
                   request.height, request.setWindowPosFlags);
}

void HideListHeaderWindow(const HWND listControl) {
    if (listControl == nullptr || ::IsWindow(listControl) == FALSE) {
        return;
    }

    if (const auto header = ListView_GetHeader(listControl); header != nullptr && ::IsWindow(header) != FALSE) {
        ::ShowWindow(header, SW_HIDE);
        ::SetWindowPos(
            header,
            nullptr,
            0,
            0,
            0,
            0,
            SWP_HIDEWINDOW | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    }
}

enum class TopAlignment { RepairClipping, ForceTop, AfterSelection };

bool FirstRowFitsAtOrigin(HWND list, const SCROLLINFO& scroll, RECT& client) {
    RECT bounds{};
    return scroll.nPos == scroll.nMin && ListView_GetItemRect(list, 0, &bounds, LVIR_BOUNDS) &&
        ::GetClientRect(list, &client) && bounds.top >= 0 && bounds.top <= 4 &&
        bounds.bottom > bounds.top && bounds.bottom <= client.bottom &&
        !(::GetWindowLongPtrW(list, GWL_STYLE) & WS_HSCROLL);
}

bool NormalizeListTopOffset(const HWND listControl, TopAlignment alignment = TopAlignment::RepairClipping) {
    if (listControl == nullptr || ::IsWindow(listControl) == FALSE || ListView_GetItemCount(listControl) <= 0) {
        return false;
    }

    SCROLLINFO scrollInfo{};
    scrollInfo.cbSize = sizeof(scrollInfo);
    scrollInfo.fMask = SIF_POS | SIF_RANGE;
    const auto hasScrollInfo = ::GetScrollInfo(listControl, SB_VERT, &scrollInfo) != FALSE;
    const auto topIndex = ListView_GetTopIndex(listControl);
    if (topIndex != 0 && (!hasScrollInfo || scrollInfo.nPos > scrollInfo.nMin)) {
        return false;
    }

    const bool forceTopCommand = alignment != TopAlignment::RepairClipping;
    if (alignment == TopAlignment::AfterSelection && topIndex == 0 && hasScrollInfo) {
        // EnsureVisible may already have restored the exact origin. A top index
        // of zero alone does not rule out a clipped row after a layout change.
        RECT client{};
        if (FirstRowFitsAtOrigin(listControl, scrollInfo, client)) return false;
    }
    if (forceTopCommand) {
        ::SendMessageW(listControl, WM_VSCROLL, SB_TOP, 0);
        ListView_EnsureVisible(listControl, 0, FALSE);
    }

    RECT firstRowRect{};
    if (ListView_GetItemRect(listControl, 0, &firstRowRect, LVIR_BOUNDS) == FALSE) {
        return false;
    }

    if (!forceTopCommand && firstRowRect.top >= 0) {
        return false;
    }

    if (forceTopCommand && ListView_GetTopIndex(listControl) == 0 && firstRowRect.top >= 0 && firstRowRect.top <= 4) {
        return false;
    }

    ListView_Scroll(listControl, 0, firstRowRect.top);

    RECT adjustedRect{};
    if (ListView_GetItemRect(listControl, 0, &adjustedRect, LVIR_BOUNDS) != FALSE && adjustedRect.top != 0) {
        ListView_Scroll(listControl, 0, adjustedRect.top);
    }

    return true;
}

struct ListViewportSnapshot {
    int itemCount = 0;
    int topIndex = -1;
    LONG topOffset = 0;
    int scrollPosition = 0;
};

ListViewportSnapshot CaptureListViewportSnapshot(const HWND listControl) {
    ListViewportSnapshot snapshot{};
    if (listControl == nullptr || ::IsWindow(listControl) == FALSE) {
        return snapshot;
    }

    snapshot.itemCount = ListView_GetItemCount(listControl);
    if (snapshot.itemCount <= 0) {
        return snapshot;
    }

    snapshot.topIndex = ListView_GetTopIndex(listControl);
    if (snapshot.topIndex >= 0) {
        RECT topRect{};
        if (ListView_GetItemRect(listControl, snapshot.topIndex, &topRect, LVIR_BOUNDS) != FALSE) {
            snapshot.topOffset = topRect.top;
        }
    }

    SCROLLINFO scrollInfo{};
    scrollInfo.cbSize = sizeof(scrollInfo);
    scrollInfo.fMask = SIF_POS;
    if (::GetScrollInfo(listControl, SB_VERT, &scrollInfo) != FALSE) {
        snapshot.scrollPosition = scrollInfo.nPos;
    }

    return snapshot;
}

bool ListViewportChanged(const ListViewportSnapshot& before, const ListViewportSnapshot& after) {
    return before.itemCount != after.itemCount ||
           before.topIndex != after.topIndex ||
           before.topOffset != after.topOffset ||
           before.scrollPosition != after.scrollPosition;
}

void RestoreListViewportSnapshot(const HWND listControl, const ListViewportSnapshot& snapshot) {
    if (listControl == nullptr || ::IsWindow(listControl) == FALSE || snapshot.topIndex < 0) {
        return;
    }

    const auto itemCount = ListView_GetItemCount(listControl);
    if (itemCount <= 0) {
        return;
    }

    const auto restoreIndex = std::clamp(snapshot.topIndex, 0, itemCount - 1);
    const auto currentTopIndex = std::clamp(ListView_GetTopIndex(listControl), 0, itemCount - 1);
    RECT rowRect{};
    if (ListView_GetItemRect(listControl, currentTopIndex, &rowRect, LVIR_BOUNDS) == FALSE) {
        ListView_EnsureVisible(listControl, restoreIndex, FALSE);
        return;
    }

    const auto rowHeight = std::max<LONG>(1, rowRect.bottom - rowRect.top);
    const auto restoreTop = rowRect.top + ((restoreIndex - currentTopIndex) * rowHeight);
    const auto scrollDelta = restoreTop - snapshot.topOffset;
    if (scrollDelta != 0) {
        ListView_Scroll(listControl, 0, scrollDelta);
    }
    NormalizeListTopOffset(listControl);
}

void InvalidateListRowNoErase(const HWND listControl, const int index) {
    if (listControl == nullptr || ::IsWindow(listControl) == FALSE || index < 0) {
        return;
    }

    RECT rowRect{};
    if (ListView_GetItemRect(listControl, index, &rowRect, LVIR_BOUNDS) == FALSE ||
        rowRect.right <= rowRect.left || rowRect.bottom <= rowRect.top) {
        return;
    }

    ::RedrawWindow(listControl, &rowRect, nullptr, RDW_INVALIDATE | RDW_NOERASE);
}

void ApplyTextControlUpdate(const MainWindowTextControlUpdate& request) {
    if (request.control == nullptr) {
        return;
    }

    ::SetWindowTextW(request.control, request.text.c_str());
}

void ApplyInvalidateRequest(const MainWindowInvalidateRequest& request) {
    if (request.control == nullptr) {
        return;
    }

    const auto* bounds = request.bounds.has_value() ? &*request.bounds : nullptr;
    ::InvalidateRect(request.control, bounds, request.eraseBackground ? TRUE : FALSE);
}

void ApplyListControlUpdate(const MainWindowListControlUpdate& request) {
    if (request.control == nullptr) {
        return;
    }

    const auto previousTopIndex = ListView_GetTopIndex(request.control);
    LONG previousTopOffset = 0;
    if (previousTopIndex >= 0) {
        RECT previousTopRect{};
        if (ListView_GetItemRect(request.control, previousTopIndex, &previousTopRect, LVIR_BOUNDS) != FALSE) {
            previousTopOffset = previousTopRect.top;
            if (previousTopIndex == 0) {
                previousTopOffset = 0;
            }
        }
    }
    const auto rowCount = std::max(0, request.content.rowCount);
    const auto ownerData = (::GetWindowLongPtrW(request.control, GWL_STYLE) & LVS_OWNERDATA) != 0;

    ::SendMessageW(request.control, WM_SETREDRAW, FALSE, 0);

    RECT clientRect{};
    ::GetClientRect(request.control, &clientRect);

    const auto header = ListView_GetHeader(request.control);
    const auto existingColumnCount = header != nullptr ? Header_GetItemCount(header) : 0;
    for (int index = existingColumnCount; index < static_cast<int>(request.content.columns.size()); ++index) {
        const auto& column = request.content.columns[static_cast<size_t>(index)];
        LVCOLUMNW definition{};
        definition.mask = LVCF_FMT | LVCF_SUBITEM | LVCF_TEXT | LVCF_WIDTH;
        definition.fmt = LVCFMT_LEFT;
        definition.iSubItem = index;
        definition.cx = column.width > 0
            ? column.width
            : std::max<int>(0, static_cast<int>(clientRect.right - clientRect.left) - 8);
        definition.pszText = const_cast<wchar_t*>(column.title.c_str());
        ListView_InsertColumn(request.control, index, &definition);
    }

    if (ownerData) {
        ListView_SetItemCountEx(
            request.control,
            rowCount,
            request.preserveScrollPosition ? LVSICF_NOSCROLL : 0);
    } else {
        ListView_DeleteAllItems(request.control);
        for (int index = 0; index < static_cast<int>(request.content.rows.size()); ++index) {
            const auto& row = request.content.rows[static_cast<size_t>(index)];
            LVITEMW item{};
            item.mask = LVIF_TEXT;
            item.iItem = index;
            item.pszText = const_cast<wchar_t*>(row.primaryText.c_str());
            ListView_InsertItem(request.control, &item);
        }
    }

    if (rowCount > 0) {
        const auto selection = std::clamp(
            request.content.selectedIndex,
            0,
            rowCount - 1);
        ListView_SetItemState(request.control, -1, 0, LVIS_SELECTED | LVIS_FOCUSED);
        ListView_SetItemState(request.control, selection, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
        if (request.preserveScrollPosition && previousTopIndex >= 0) {
            const auto restoreIndex = std::clamp(
                previousTopIndex,
                0,
                rowCount - 1);
            const auto currentTopIndex = ListView_GetTopIndex(request.control);
            RECT rowRect{};
            if (ListView_GetItemRect(
                    request.control,
                    std::clamp(currentTopIndex, 0, rowCount - 1),
                    &rowRect,
                    LVIR_BOUNDS)) {
                const auto rowHeight = std::max<LONG>(1, rowRect.bottom - rowRect.top);
                const auto restoreTop = rowRect.top + ((restoreIndex - currentTopIndex) * rowHeight);
                const auto scrollDelta = restoreTop - previousTopOffset;
                if (scrollDelta != 0) {
                    ListView_Scroll(request.control, 0, scrollDelta);
                }
            } else {
                ListView_EnsureVisible(request.control, restoreIndex, FALSE);
            }
        } else {
            ListView_EnsureVisible(request.control, selection, FALSE);
            if (selection == 0 || ListView_GetTopIndex(request.control) == 0) {
                NormalizeListTopOffset(request.control, TopAlignment::ForceTop);
            }
        }
        NormalizeListTopOffset(request.control);
    }

    ::SendMessageW(request.control, WM_SETREDRAW, TRUE, 0);
    // The native scrollbar layout is deferred while redraw is disabled. Measure
    // only after enabling it, otherwise the first 0 -> N update sizes the column
    // to the old width and introduces a spurious horizontal scrollbar.
    ::GetClientRect(request.control, &clientRect);
    const auto fittedWidth = std::max<int>(0, static_cast<int>(clientRect.right - clientRect.left) - 8);
    if (!request.content.columns.empty()) {
        const int width = ListView_GetColumnWidth(request.control, 0);
        // An empty virtual list draws its status across the client, not the column.
        // Don't expand into the scrollbar's space just to shrink again on arrival.
        if (width > fittedWidth || (width < fittedWidth && (!ownerData || rowCount > 0))) {
            ListView_SetColumnWidth(request.control, 0, fittedWidth);
        }
    }
    ::RedrawWindow(request.control, nullptr, nullptr, RDW_INVALIDATE | RDW_NOERASE);
}

std::wstring ReadTextControlValue(const HWND control) {
    if (control == nullptr) {
        return L"";
    }

    const auto length = ::GetWindowTextLengthW(control);
    if (length <= 0) {
        return L"";
    }

    std::wstring text(static_cast<size_t>(length) + 1, L'\0');
    const auto copied = ::GetWindowTextW(control, text.data(), length + 1);
    if (copied <= 0) {
        return L"";
    }

    text.resize(static_cast<size_t>(copied));
    return text;
}

int ReadListSelectionValue(const HWND control) {
    if (control == nullptr) {
        return 0;
    }

    const auto selection = ListView_GetNextItem(control, -1, LVNI_SELECTED);
    return selection < 0 ? 0 : selection;
}

std::wstring DisplayTextForItem(const ActivePageItemMetadata& item, const bool searching) {
    if (searching && !item.searchPreview.empty()) {
        auto context = CollapseSearchContext(item.searchPreview);
        if (!context.empty()) return context;
    }
    if (item.tab == PopupTab::Favorites) {
        if (!item.title.empty()) {
            const auto singleLine = CollapsePreviewText(item.title);
            if (!singleLine.empty()) {
                return singleLine;
            }
        }

        if (!item.note.empty()) {
            const auto singleLine = CollapsePreviewText(item.note);
            if (!singleLine.empty()) {
                return singleLine;
            }
        }

        if (!item.textContent.empty()) {
            const auto singleLine = CollapsePreviewText(item.textContent);
            if (!singleLine.empty()) {
                return singleLine;
            }
        }
    }

    if (item.kind == ItemKind::Image) {
        if (!item.title.empty()) {
            return item.title.substr(0, kDisplayTextLimit);
        }

        const auto filename = ExtractFileName(item.imageRelPath.empty() ? item.thumbRelPath : item.imageRelPath);
        if (!filename.empty()) {
            return filename;
        }

        return UiText(L"Image clip", L"剪贴板图片");
    }

    if (!item.textContent.empty()) {
        const auto singleLine = CollapsePreviewText(item.textContent);
        if (!singleLine.empty()) {
            return singleLine;
        }
    }

    if (!item.title.empty()) {
        return item.title.substr(0, kDisplayTextLimit);
    }

    if (!item.note.empty()) {
        return item.note.substr(0, kDisplayTextLimit);
    }

    if (!item.imageRelPath.empty()) {
        return item.imageRelPath;
    }

    if (!item.thumbRelPath.empty()) {
        return item.thumbRelPath;
    }

    return L"";
}

bool RectHasArea(const RECT& rect) {
    return rect.right > rect.left && rect.bottom > rect.top;
}

int RowActionId(const RowAction action) {
    return static_cast<int>(action);
}

std::vector<RowActionButton> BuildRowActionButtons(const RECT& cardRect, const ActivePageItemMetadata& item) {
    std::vector<RowActionButton> buttons;
    if (item.tab == PopupTab::Favorites) {
        buttons.push_back(RowActionButton{RowAction::TogglePin, {}, UiText(L"Pin", L"置顶"), item.pinned});
        buttons.push_back(RowActionButton{RowAction::EditFavorite, {}, UiText(L"Edit", L"编辑"), false});
        buttons.push_back(RowActionButton{RowAction::DeleteFavorite, {}, UiText(L"Del", L"删除"), false});
    } else if (item.historyId.has_value()) {
        buttons.push_back(RowActionButton{RowAction::ShowHistoryContext, {}, UiText(L"Near", L"附近"), false});
        buttons.push_back(RowActionButton{RowAction::ToggleFavorite, {}, UiText(L"Fav", L"收藏"), false});
        buttons.push_back(RowActionButton{RowAction::TogglePin, {}, UiText(L"Pin", L"置顶"), item.pinned});
        buttons.push_back(RowActionButton{RowAction::DeleteHistory, {}, UiText(L"Del", L"删除"), false});
    }

    if (buttons.empty()) {
        return buttons;
    }

    const auto totalWidth = (static_cast<int>(buttons.size()) * kRowActionButtonWidth) +
        ((static_cast<int>(buttons.size()) - 1) * kRowActionButtonGap);
    auto left = cardRect.right - kRowActionRightInset - totalWidth;
    const auto top = cardRect.top + kRowActionTopInset;
    for (auto& button : buttons) {
        button.bounds = RECT{
            left,
            top,
            left + kRowActionButtonWidth,
            top + kRowActionButtonHeight,
        };
        left += kRowActionButtonWidth + kRowActionButtonGap;
    }

    return buttons;
}

RowAction ResolveRowActionAtPoint(const std::vector<RowActionButton>& buttons, const POINT& point) {
    for (const auto& button : buttons) {
        if (PointInBounds(button.bounds, point)) {
            return button.action;
        }
    }

    return RowAction::None;
}

void DrawRowActionButton(HDC deviceContext, const RowActionButton& button, const bool hovered) {
    const auto fill = button.active
        ? kRowActionActiveSurface
        : hovered ? kRowActionHoverSurface : kRowActionSurface;
    const auto border = button.active
        ? kRowActionActiveBorder
        : hovered ? kRowActionHoverBorder : kRowActionBorder;
    FillRoundedRect(deviceContext, button.bounds, fill, border);
    ::SetBkMode(deviceContext, TRANSPARENT);
    ::SetTextColor(deviceContext, kRowActionText);
    const auto oldFont = ::SelectObject(deviceContext, ItemMetaFont());
    RECT textRect = button.bounds;
    ::DrawTextW(
        deviceContext,
        button.label,
        -1,
        &textRect,
        DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
    ::SelectObject(deviceContext, oldFont);
}

std::wstring DetailTextForItem(const ActivePageItemMetadata& item, const bool searching,
                             const HistorySortMode sortMode = HistorySortMode::ListOrder) {
    if (sortMode != HistorySortMode::ListOrder && item.historyId) {
        auto timestamp = sortMode == HistorySortMode::FirstCaptured ? item.createdAt : item.updatedAt;
        if (timestamp >= 1000000000LL && timestamp <= 9999999999LL) timestamp *= 1000;
        const std::time_t seconds = timestamp / 1000;
        std::tm local{};
        wchar_t formatted[32]{};
        std::wstring time = UiText(L"Unknown time", L"时间未知");
        if (timestamp > 0 && localtime_s(&local, &seconds) == 0 &&
            std::wcsftime(formatted, std::size(formatted), L"%Y-%m-%d %H:%M:%S", &local)) time = formatted;
        return (item.contextAnchor ? std::wstring(UiText(L"Located item · ", L"定位记录 · ")) : std::wstring{}) + time;
    }
    if (searching && !item.searchPreview.empty() && item.tab == PopupTab::Favorites && !item.title.empty()) {
        const auto title = CollapsePreviewText(item.title);
        if (!title.empty() && title != CollapseSearchContext(item.searchPreview)) return title;
    }
    auto appendMeta = [](std::wstring base, const std::wstring& addition) {
        if (addition.empty()) {
            return base;
        }
        if (!base.empty()) {
            base += L" | ";
        }
        base.append(addition, 0, kDisplayTextLimit - std::min(base.size(), kDisplayTextLimit));
        return base;
    };

    if (item.tab == PopupTab::Favorites && item.kind != ItemKind::Image) {
        if (!item.note.empty() && item.note != item.title) {
            return item.note.substr(0, kDisplayTextLimit);
        }
        if (!item.textContent.empty() && item.textContent != item.title && item.textContent != item.note) {
            return item.textContent.substr(0, kDisplayTextLimit);
        }
        std::wstring detail;
        if (!item.groupName.empty()) {
            detail = appendMeta(detail, item.groupName);
        }
        if (item.pasteCount > 0) {
            detail = appendMeta(detail, std::wstring(UiText(L"Used ", L"使用次数 ")) + std::to_wstring(item.pasteCount));
        }
        return detail;
    }

    if (item.kind == ItemKind::Image) {
        std::wstring detail = item.tab == PopupTab::Favorites ? UiText(L"Saved image", L"已收藏图片") : UiText(L"Image clip", L"剪贴板图片");
        if (!item.note.empty()) {
            detail = appendMeta(detail, item.note);
        }
        if (!item.groupName.empty()) {
            detail = appendMeta(detail, item.groupName);
        }
        if (!item.sourceApp.empty()) {
            detail = appendMeta(detail, item.sourceApp);
        }
        if (item.pasteCount > 0) {
            detail = appendMeta(detail, std::wstring(UiText(L"Used ", L"使用次数 ")) + std::to_wstring(item.pasteCount));
        }
        if (item.imported) {
            detail = appendMeta(detail, UiText(L"Imported", L"已导入"));
        }
        return detail;
    }

    std::wstring detail;
    if (!item.title.empty() && item.title != item.textContent) {
        detail = appendMeta(detail, item.title);
    }
    if (!item.note.empty()) {
        detail = appendMeta(detail, item.note);
    }
    if (!item.sourceApp.empty()) {
        detail = appendMeta(detail, item.sourceApp);
    }
    if (item.pasteCount > 0) {
        detail = appendMeta(detail, std::wstring(UiText(L"Used ", L"使用次数 ")) + std::to_wstring(item.pasteCount));
    }
    if (item.imported) {
        detail = appendMeta(detail, UiText(L"Imported", L"已导入"));
    }
    if (detail.empty()) {
        detail = UiText(L"Text", L"文本");
    }
    return detail;
}

LRESULT CALLBACK ListControlSubclassProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam,
                                         UINT_PTR, DWORD_PTR refData) {
    auto* window = reinterpret_cast<MainWindow*>(refData);
    if (window == nullptr) {
        return DefSubclassProc(hwnd, message, wParam, lParam);
    }

    switch (message) {
        case WM_ERASEBKGND:
            return 1;
        case WM_MOUSEMOVE: {
            POINT point{
                static_cast<LONG>(static_cast<SHORT>(LOWORD(lParam))),
                static_cast<LONG>(static_cast<SHORT>(HIWORD(lParam)))
            };
            window->HandleListPointerMove(point);
            return DefSubclassProc(hwnd, message, wParam, lParam);
        }
        case WM_MOUSELEAVE:
            window->HandleListPointerLeave();
            return DefSubclassProc(hwnd, message, wParam, lParam);
        case WM_MOUSEWHEEL: {
            const auto before = CaptureListViewportSnapshot(hwnd);
            const auto result = DefSubclassProc(hwnd, message, wParam, lParam);
            bool normalized = false;
            if (GET_WHEEL_DELTA_WPARAM(wParam) > 0) {
                normalized = NormalizeListTopOffset(hwnd);
            }
            if (normalized || ListViewportChanged(before, CaptureListViewportSnapshot(hwnd))) {
                window->HandleListPointerLeave();
                window->ScheduleFullListRepaint();
            }
            return result;
        }
        case WM_VSCROLL: {
            const auto before = CaptureListViewportSnapshot(hwnd);
            const auto result = DefSubclassProc(hwnd, message, wParam, lParam);
            const auto scrollRequest = LOWORD(wParam);
            bool normalized = false;
            if (scrollRequest == SB_TOP || scrollRequest == SB_LINEUP || scrollRequest == SB_PAGEUP ||
                scrollRequest == SB_THUMBPOSITION || scrollRequest == SB_ENDSCROLL) {
                normalized = NormalizeListTopOffset(hwnd);
            }
            if (normalized || ListViewportChanged(before, CaptureListViewportSnapshot(hwnd))) {
                window->HandleListPointerLeave();
                window->ScheduleFullListRepaint();
            }
            return result;
        }
        case WM_KEYDOWN: {
            const auto scrollKey =
                wParam == VK_HOME || wParam == VK_UP || wParam == VK_PRIOR || wParam == VK_DOWN || wParam == VK_NEXT ||
                wParam == VK_END;
            const auto before = scrollKey ? CaptureListViewportSnapshot(hwnd) : ListViewportSnapshot{};
            const auto result = DefSubclassProc(hwnd, message, wParam, lParam);
            bool normalized = false;
            if (wParam == VK_HOME || wParam == VK_UP || wParam == VK_PRIOR) {
                normalized = NormalizeListTopOffset(hwnd,
                    wParam == VK_HOME ? TopAlignment::ForceTop : TopAlignment::RepairClipping);
            }
            if (scrollKey && (normalized || ListViewportChanged(before, CaptureListViewportSnapshot(hwnd)))) {
                window->HandleListPointerLeave();
                window->ScheduleFullListRepaint();
            }
            return result;
        }
        default:
            return DefSubclassProc(hwnd, message, wParam, lParam);
    }
}

}  // namespace

MainWindow::ListPaintBuffer::~ListPaintBuffer() { Reset(); }

void MainWindow::ListPaintBuffer::Reset() {
    titlePage.reset();
    if (previousBitmap != nullptr) ::SelectObject(dc, previousBitmap);
    if (bitmap != nullptr) ::DeleteObject(bitmap);
    if (dc != nullptr) ::DeleteDC(dc);
    dc = nullptr;
    bitmap = nullptr;
    previousBitmap = nullptr;
    size = {};
}

bool MainWindow::ListPaintBuffer::Ensure(const int width, const int height) {
    if (dc != nullptr && size.cx == width && size.cy == height) return true;
    Reset();
    dc = ::CreateCompatibleDC(nullptr);
    if (dc == nullptr) return false;
    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = width;
    info.bmiHeader.biHeight = -height;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;
    void* pixels = nullptr;
    bitmap = ::CreateDIBSection(dc, &info, DIB_RGB_COLORS, &pixels, nullptr, 0);
    if (bitmap == nullptr) { Reset(); return false; }
    previousBitmap = ::SelectObject(dc, bitmap);
    if (previousBitmap == nullptr || previousBitmap == HGDI_ERROR) {
        previousBitmap = nullptr;
        Reset();
        return false;
    }
    size = SIZE{width, height};
    return true;
}

// WM_TIMER can arrive a full tick late. Wake the UI close to the deadline
// without changing the system clock resolution. The ordinary window timer
// remains armed if this optional wake is unavailable or the post fails.
struct MainWindow::SearchWake {
    explicit SearchWake(HWND window) {
        // Older systems reject CREATE_WAITABLE_TIMER_HIGH_RESOLUTION.
        constexpr DWORD highResolution = 0x00000002;
        timer = ::CreateWaitableTimerExW(nullptr, nullptr, highResolution, TIMER_MODIFY_STATE | SYNCHRONIZE);
        if (timer) wait = ::CreateThreadpoolWait(&Ready, window, nullptr);
    }

    SearchWake(const SearchWake&) = delete;
    SearchWake& operator=(const SearchWake&) = delete;
    ~SearchWake() {
        Cancel();
        if (wait) {
            ::WaitForThreadpoolWaitCallbacks(wait, TRUE);
            ::CloseThreadpoolWait(wait);
        }
        if (timer) ::CloseHandle(timer);
    }

    void Arm(UINT delayMillis) const {
        if (!wait) return;
        LARGE_INTEGER due{};
        due.QuadPart = -10000LL * delayMillis;
        if (::SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE))
            ::SetThreadpoolWait(wait, timer, nullptr);
    }

    void Cancel() const {
        if (!wait) return;
        ::SetThreadpoolWait(wait, nullptr, nullptr);
        ::CancelWaitableTimer(timer);
    }

private:
    // Never touch MainWindow from a pool thread. The existing UI-side elapsed
    // check also rejects an old wake that races a new edit or cancellation.
    static void CALLBACK Ready(PTP_CALLBACK_INSTANCE, void* target, PTP_WAIT, TP_WAIT_RESULT result) {
        if (result == WAIT_OBJECT_0)
            ::PostMessageW(static_cast<HWND>(target), WM_TIMER, kSearchDebounceTimer, 0);
    }
    HANDLE timer{};
    PTP_WAIT wait{};
};

void MainWindow::CancelSearchTimer() {
    if (searchWake_) searchWake_->Cancel();
    if (hwnd_) ::KillTimer(hwnd_, kSearchDebounceTimer);
}

MainWindow::MainWindow(MainWindowCallbacks callbacks, MainWindowPlatformHooks platformHooks)
    : callbacks_(std::move(callbacks)), platformHooks_(std::move(platformHooks)) {}

MainWindow::~MainWindow() {
    searchWake_.reset();
    AsyncImageCache::Shared().Cancel(imageClientId_);
    contentModel_ = nullptr;
    previewWindow_ = nullptr;
    if (listControl_ != nullptr && ::IsWindow(listControl_)) {
        ListView_SetImageList(listControl_, nullptr, LVSIL_SMALL);
        ::RemoveWindowSubclass(listControl_, ListControlSubclassProc, 2);
    }
    if (hwnd_ != nullptr && ::IsWindow(hwnd_)) {
        CancelSearchTimer();
        if (ownsWindow_) ::DestroyWindow(hwnd_);
        else ::RemoveWindowSubclass(hwnd_, MainWindowSubclassProc, 1);
    }
    if (listRowImageList_ != nullptr) {
        ::ImageList_Destroy(listRowImageList_);
        listRowImageList_ = nullptr;
    }
}

bool MainWindow::SearchEditHasFocus() const {
    return searchEdit_ != nullptr && ::IsWindow(searchEdit_) != FALSE && ::GetFocus() == searchEdit_;
}

void MainWindow::SelectAllSearchText() const {
    if (searchEdit_ != nullptr && ::IsWindow(searchEdit_) != FALSE) {
        ::SendMessageW(searchEdit_, EM_SETSEL, 0, -1);
    }
}

bool MainWindow::Create(HINSTANCE instance) {
    INITCOMMONCONTROLSEX commonControls{};
    commonControls.dwSize = sizeof(commonControls);
    commonControls.dwICC = ICC_LISTVIEW_CLASSES;
    ::InitCommonControlsEx(&commonControls);

    instance_ = instance;
    platformState_.lastClassRequest = BuildClassRequest(instance_);
    const auto createRequest = BuildCreateRequest(instance_);
    platformState_.lastCreateRequest = createRequest;

    if (platformHooks_.createWindow) {
        hwnd_ = platformHooks_.createWindow(instance_);
        created_ = hwnd_ != nullptr;
        if (created_) {
            EnsureChildControls();
        }
        return created_;
    }

    if (instance_ == nullptr) {
        hwnd_ = nullptr;
        created_ = true;
        return true;
    }

    if (platformHooks_.registerWindowClass) {
        if (platformHooks_.registerWindowClass(*platformState_.lastClassRequest) == 0) {
            hwnd_ = nullptr;
            created_ = false;
            return false;
        }
    } else if (RegisterClassFromRequest(*platformState_.lastClassRequest) == 0) {
        hwnd_ = nullptr;
        created_ = false;
        return false;
    }

    if (platformHooks_.createWindowFromRequest) {
        hwnd_ = platformHooks_.createWindowFromRequest(createRequest);
    } else {
        hwnd_ = CreateWindowFromRequest(createRequest);
        ownsWindow_ = hwnd_ != nullptr;
    }

    created_ = hwnd_ != nullptr;
    if (created_) {
        ::SetWindowSubclass(hwnd_, MainWindowSubclassProc, 1, reinterpret_cast<DWORD_PTR>(this));
        EnsureChildControls();
    }
    return created_;
}

bool MainWindow::IsCreated() const noexcept {
    return created_;
}

bool MainWindow::RouteCommand(MainWindowCommand command) {
    switch (command) {
        case MainWindowCommand::ToggleVisibility:
            TogglePopup();
            return true;
        case MainWindowCommand::ShowHistory:
            SwitchTab(PopupTab::History);
            ShowPopup();
            return true;
        case MainWindowCommand::ShowImages:
            SwitchTab(PopupTab::Images);
            ShowPopup();
            return true;
        case MainWindowCommand::ShowFavorites:
            SwitchTab(PopupTab::Favorites);
            ShowPopup();
            return true;
        case MainWindowCommand::FocusSearch:
            FocusSearch();
            return true;
        case MainWindowCommand::Hide:
            HidePopup();
            return true;
        default:
            return false;
    }
}

bool MainWindow::RouteKeyDown(
    const UINT virtualKey,
    const MainWindowKeyModifiers modifiers,
    const long long now) {
    return RouteKeyDown(virtualKey, modifiers, now, pasteToTop_);
}

bool MainWindow::RouteKeyDown(
    const UINT virtualKey,
    const MainWindowKeyModifiers modifiers,
    const long long now,
    const bool moveToTop) {
    if (virtualKey == VK_F5 && state_.IsVisible() && contentModel_) {
        contentModel_->Refresh();
        return true;
    }
    if (pendingSearch_ && (virtualKey == VK_RETURN || virtualKey == VK_F2 ||
        virtualKey == VK_APPS || (modifiers.shiftPressed && virtualKey == VK_F10) ||
        (!SearchEditHasFocus() && virtualKey == VK_DELETE))) {
        // The visible rows belong to the previous query until the debounce fires.
        // Do not paste, edit or delete one of those stale rows.
        ApplyPendingSearch();
        return true;
    }
    if (state_.IsVisible() && modifiers.controlPressed && virtualKey == VK_RETURN) {
        return ShowSelectedHistoryContext();
    }
    if (state_.IsVisible() && (virtualKey == VK_APPS || (modifiers.shiftPressed && virtualKey == VK_F10))) {
        return ShowHistoryContextMenu();
    }
    if (modifiers.controlPressed && virtualKey == static_cast<UINT>('A')) {
        if (!state_.IsVisible()) {
            return false;
        }

        state_.SetFocusTarget(PopupFocusTarget::Search);
        ApplyFocusTarget();
        SelectAllSearchText();
        return true;
    }

    if (SearchEditHasFocus()) {
        if (modifiers.controlPressed || virtualKey == VK_DELETE) {
            return false;
        }
    }

    if (modifiers.controlPressed) {
        switch (virtualKey) {
            case static_cast<UINT>('D'):
                if (!state_.IsVisible() ||
                    (state_.ActiveTab() != PopupTab::History && state_.ActiveTab() != PopupTab::Images)) {
                    return false;
                }

                return ToggleFavoriteOnSelectedHistoryItem(now).has_value();
            case static_cast<UINT>('F'):
                FocusSearch();
                return true;
            default:
                break;
        }
    }

    if (!state_.IsVisible()) {
        return false;
    }

    if (virtualKey == VK_F2) {
        if (state_.ActiveTab() != PopupTab::Favorites) {
            return false;
        }

        FavoriteEditDialog dialog(callbacks_.presentFavoriteEditDialog);
        return EditSelectedFavorite(dialog).has_value();
    }

    switch (virtualKey) {
        case VK_UP:
            SetSelectedIndex(state_.SelectedIndex() - 1);
            return true;
        case VK_DOWN:
            SetSelectedIndex(state_.SelectedIndex() + 1);
            return true;
        case VK_DELETE:
            if (state_.ActiveTab() == PopupTab::Favorites) {
                return DeleteSelectedFavorite();
            }

            return DeleteSelectedHistoryItem();
        case VK_RETURN:
            return ExecuteSelectedItem(moveToTop, now);
        case VK_ESCAPE:
            if (ReturnFromHistoryContext()) return true;
            HidePopup();
            return true;
        case VK_TAB: {
            const auto resolvedAction = ResolveTabKeyAction(modifiers.shiftPressed);
            const auto action = resolvedAction.value_or(
                modifiers.shiftPressed ? MainWindowTabKeyAction::FocusSearch : MainWindowTabKeyAction::SwitchToNextTab);
            return ApplyTabKeyAction(action);
        }
        default:
            return false;
    }
}

bool MainWindow::RouteKeyDown(
    const UINT virtualKey,
    const bool shiftPressed,
    const long long now) {
    return RouteKeyDown(virtualKey, shiftPressed, now, pasteToTop_);
}

bool MainWindow::RouteKeyDown(
    const UINT virtualKey,
    const bool shiftPressed,
    const long long now,
    const bool moveToTop) {
    return RouteKeyDown(virtualKey, MainWindowKeyModifiers{shiftPressed, false}, now, moveToTop);
}

bool MainWindow::RouteCharacterInput(const wchar_t character) {
    if (!state_.IsVisible()) {
        return false;
    }

    if (searchEdit_ != nullptr && ::IsWindow(searchEdit_) != FALSE && ::GetFocus() == searchEdit_) {
        return false;
    }

    if (character != VK_BACK && (character < L' ' || character == 0x7F)) return false;
    auto search = pendingSearch_.value_or(state_.Search());
    if (character == VK_BACK) {
        if (search.empty()) return true;
        search.pop_back();
    } else {
        search.push_back(character);
    }
    const auto end = static_cast<LPARAM>(search.size());
    ScheduleSearch(std::move(search));
    SyncSearchControl();
    state_.SetFocusTarget(PopupFocusTarget::Search);
    ApplyFocusTarget();
    if (SearchEditHasFocus()) ::SendMessageW(searchEdit_, EM_SETSEL, end, end);
    return true;
}

bool MainWindow::CanResumeHistoryList() const {
    const auto selection = state_.SelectedIndex();
    if (state_.IsVisible() || !platformState_.hideRequestCount || pendingSearch_ || state_.ActiveTab() != PopupTab::History ||
        !contentModel_ || state_.Search() != contentModel_->Search() || !contentModel_->CanResumeHistory(selection) ||
        platformHooks_.syncListContent || listView_.RowCount() != contentModel_->RowCount() ||
        listView_.SelectedIndex() != selection || !listView_.Rows().empty() || !::IsWindow(listControl_))
        return false;

    // A wheel scroll can leave the selection outside the visible rows. Let
    // the normal update repair the layout if the list is no longer at the top.
    constexpr auto required = WS_VISIBLE | LVS_REPORT | LVS_OWNERDATA | LVS_SINGLESEL;
    constexpr auto selected = LVIS_SELECTED | LVIS_FOCUSED;
    if ((::GetWindowLongPtrW(listControl_, GWL_STYLE) & (required | LVS_TYPEMASK)) != required ||
        ListView_GetItemCount(listControl_) != listView_.RowCount() ||
        ListView_GetItemState(listControl_, selection, selected) != selected || ListView_GetTopIndex(listControl_) != 0)
        return false;
    SCROLLINFO scroll{sizeof(scroll), SIF_POS | SIF_RANGE};
    RECT client{}, bounds{};
    if (!::GetScrollInfo(listControl_, SB_VERT, &scroll) || !FirstRowFitsAtOrigin(listControl_, scroll, client) ||
        client.right <= 8 || ListView_GetColumnWidth(listControl_, 0) != client.right - 8) return false;
    return !selection || (ListView_GetItemRect(listControl_, selection, &bounds, LVIR_BOUNDS) &&
        bounds.top >= 0 && bounds.bottom > bounds.top && bounds.bottom <= client.bottom);
}

void MainWindow::ShowPopup() {
    const bool resume = CanResumeHistoryList();
    if (contentModel_) contentModel_->SetVisible(true);
    if (!state_.IsVisible()) {
        state_.ToggleVisible();
    }
    state_.SetFocusTarget(autoFocusSearch_ ? PopupFocusTarget::Search : PopupFocusTarget::List);

    if (resume) {
        // Keep existing row layouts. Repaint normally so hover, images and the
        // current selection are drawn again, even on a different monitor.
        PruneResolvedHistoryRows();
        ::RedrawWindow(listControl_, nullptr, nullptr, RDW_INVALIDATE | RDW_NOERASE);
        SyncPreviewWindow();
    } else {
        RefreshContentModel();
        SyncSelectionFromState();
    }
    EmitShowRequest();
}

void MainWindow::TogglePopup() {
    if (state_.IsVisible()) {
        HidePopup();
        return;
    }

    ShowPopup();
}

void MainWindow::OpenPopupFresh() {
    if (contentModel_ && contentModel_->InHistoryContext()) { ShowPopup(); return; }
    if (contentModel_) contentModel_->SetVisible(true);
    state_.OpenFresh();
    state_.SetFocusTarget(autoFocusSearch_ ? PopupFocusTarget::Search : PopupFocusTarget::List);
    RefreshContentModel();
    SyncSelectionFromState();
    EmitShowRequest();
}

void MainWindow::HidePopup() {
    AsyncImageCache::Shared().Cancel(imageClientId_);
    if (!state_.IsVisible()) {
        return;
    }

    HandleListPointerLeave();
    if (pendingSearch_) {
        state_.SetSearch(std::move(*pendingSearch_));
        pendingSearch_.reset();
        CancelSearchTimer();
    }
    state_.Hide();
    if (contentModel_) contentModel_->SetVisible(false);
    ++platformState_.hideRequestCount;
    if (platformHooks_.hideWindow) {
        platformHooks_.hideWindow(hwnd_);
    } else {
        const auto request = BuildHideRequest();
        if (platformHooks_.applyVisibilityRequest) {
            platformHooks_.applyVisibilityRequest(request);
        } else {
            ApplyVisibilityRequest(request);
        }
    }

    if (callbacks_.onHide) {
        callbacks_.onHide();
    }

    SyncPreviewWindow();
}

void MainWindow::FocusSearch() {
    ApplyPendingSearch();
    if (state_.IsVisible()) {
        state_.SetFocusTarget(PopupFocusTarget::Search);
        EmitShowRequest(false);
        return;
    }

    if (contentModel_) contentModel_->SetVisible(true);
    state_.ToggleVisible();
    state_.SetSelectedIndex(0);
    state_.SetFocusTarget(PopupFocusTarget::Search);
    RefreshContentModel();
    SyncSelectionFromState();
    SyncSearchControl();
    EmitShowRequest();
}

void MainWindow::SwitchTab(PopupTab tab) {
    AsyncImageCache::Shared().Cancel(imageClientId_);
    HandleListPointerLeave();
    state_.SwitchTab(tab);
    if (contentModel_ && contentModel_->InHistoryContext()) contentModel_->SwitchTab(tab);
    EnsureListImageList();
    RefreshContentModel();
    SyncSelectionFromState();
    ScheduleFullListRepaint(true);
    if (hwnd_ != nullptr && ::IsWindow(hwnd_) != FALSE) {
        ::InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

void MainWindow::ScheduleSearch(std::wstring text) {
    if (text == state_.Search()) {
        if (pendingSearch_) {
            pendingSearch_.reset();
            CancelSearchTimer();
            SyncPreviewWindow();
        }
        return;
    }
    if (!hwnd_ || !::IsWindow(hwnd_)) { SetSearch(std::move(text), false); return; }
    if (pendingSearch_ == text) return;
    const auto tick = platformHooks_.searchTickMillis ? platformHooks_.searchTickMillis() : ::GetTickCount64();
    if (pendingSearch_ && !searchDelayMillis_ && pendingSearch_->size() > 2 &&
        text.size() > pendingSearch_->size() && text.compare(0, pendingSearch_->size(), *pendingSearch_) == 0) {
        // The posted wake reads pendingSearch_ when delivered; don't turn a queued suffix into a timer.
        lastSearchEditTick_ = tick;
        *pendingSearch_ = std::move(text);
        if (platformHooks_.onSearchScheduled) platformHooks_.onSearchScheduled(*pendingSearch_, 0);
        return;
    }
    const auto gap = tick - lastSearchEditTick_;
    searchDelayMillis_ = 0;
    if (!text.empty() && text.size() <= 2) {
        searchDelayMillis_ = kSearchBurstWindowMillis; // Broad prefixes usually get another key.
    } else if (!text.empty() && lastSearchEditTick_ && gap < kSearchBurstWindowMillis) {
        // Wait one observed key interval plus slack, not a full slow-typing interval.
        searchDelayMillis_ = std::clamp(static_cast<UINT>(gap + gap / 2), kMinSearchDelayMillis, kSearchBurstWindowMillis);
    }
    lastSearchEditTick_ = tick;
    // Prime candidates once during typing, without changing when the final search is dispatched.
    if (searchDelayMillis_ && contentModel_ && text.size() == 4 && pendingSearch_ &&
        pendingSearch_->size() == 3 && text.compare(0, 3, *pendingSearch_) == 0 &&
        text.find_first_not_of(L"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789") == text.npos) {
        contentModel_->PrimeSearchCount(text);
    }
    pendingSearch_ = std::move(text);
    if (!searchDelayMillis_) {
        CancelSearchTimer();
        if (::PostMessageW(hwnd_, kDispatchSearchMessage, 0, 0)) {
            if (platformHooks_.onSearchScheduled) platformHooks_.onSearchScheduled(*pendingSearch_, 0);
            return;
        }
        searchDelayMillis_ = kMinSearchDelayMillis;
    }
    // Preserve native inter-key timing. Both timer sources check the same
    // precise start time so a queued wake cannot publish an earlier edit.
    searchTimerStart_ = platformHooks_.searchTickMillis ? tick : SearchTimerMillis();
    if (platformHooks_.onSearchScheduled) platformHooks_.onSearchScheduled(*pendingSearch_, searchDelayMillis_);
    if (!pendingSearch_) return;
    if (!::SetTimer(hwnd_, kSearchDebounceTimer, searchDelayMillis_, nullptr)) {
        ApplyPendingSearch();
        return;
    }
    if (pendingSearch_->size() > 2) {
        if (!searchWake_) searchWake_.reset(new (std::nothrow) SearchWake(hwnd_));
        if (searchWake_) searchWake_->Arm(searchDelayMillis_);
    } else if (searchWake_) {
        searchWake_->Cancel();
    }
}

void MainWindow::DispatchScheduledSearch(const bool timer) {
    if (!pendingSearch_ || timer != (searchDelayMillis_ != 0)) return;
    // KillTimer does not remove a timer message already in the queue.
    if (timer) {
        const auto now = platformHooks_.searchTickMillis ? platformHooks_.searchTickMillis() : SearchTimerMillis();
        const auto elapsed = now - searchTimerStart_;
        if (elapsed < searchDelayMillis_ && ::SetTimer(hwnd_, kSearchDebounceTimer,
                static_cast<UINT>(searchDelayMillis_ - elapsed), nullptr)) return;
    }
    ApplyPendingSearch();
}

void MainWindow::ApplyPendingSearch() {
    if (!pendingSearch_) return;
    if (platformHooks_.onSearchApplying) platformHooks_.onSearchApplying(*pendingSearch_);
    SetSearch(std::move(*pendingSearch_), false); // Disarms the timer and clears the pending edit.
}

void MainWindow::OnAsyncImageReady(const ULONG_PTR client) {
    if (client == imageClientId_) ScheduleFullListRepaint();
}

void MainWindow::OnNativeWindowDestroyed() {
    searchWake_.reset();
    listPaintBuffer_.Reset();
    AsyncImageCache::Shared().Cancel(imageClientId_);
    pendingSearch_.reset();
    hwnd_ = nullptr;
    searchEdit_ = nullptr;
    listControl_ = nullptr;
    ownsWindow_ = false;
}

void MainWindow::SetActivityText(std::wstring text) {
    activityText_ = std::move(text);
    if (hwnd_ != nullptr) {
        RECT subtitleRect{0, 22, windowWidth_, 48};
        ::InvalidateRect(hwnd_, &subtitleRect, FALSE);
    }
}

const std::wstring& MainWindow::ActivityText() const noexcept { return activityText_; }

void MainWindow::SetDataActionsEnabled(const bool enabled) {
    dataActionsEnabled_ = enabled;
    if (!enabled) pendingPasteExecution_.reset();
    InvalidateListControl();
}

bool MainWindow::BeginDataAction() {
    if (!dataActionsEnabled_ || pendingSearch_) return false;
    if (contentModel_ && contentModel_->IsRestoringHistorySelection()) return false;
    if (activityText_ == DataBusyText()) SetActivityText(L"");
    return true;
}

void MainWindow::SetSearch(std::wstring value, const bool syncSearchControl) {
    AsyncImageCache::Shared().Cancel(imageClientId_);
    pendingSearch_.reset();
    if (syncSearchControl) lastSearchEditTick_ = 0;
    CancelSearchTimer();
    state_.SetSearch(std::move(value));
    RefreshContentModel();
    SyncSelectionFromState();
    if (syncSearchControl) {
        SyncSearchControl();
    }
    if (hwnd_ != nullptr) ::InvalidateRect(hwnd_, nullptr, FALSE);
}

void MainWindow::SyncHistoryContextView() {
    state_.SwitchTab(contentModel_->ActiveTab());
    state_.SetSearch(contentModel_->Search());
    state_.SetFocusTarget(PopupFocusTarget::List);
    SyncSearchControl();
    HandleListPointerLeave();
    HandleContentModelRefreshed();
    ApplyFocusTarget();
}

bool MainWindow::ShowSelectedHistoryContext(const HistorySortMode sortMode) try {
    if (pendingSearch_) { ApplyPendingSearch(); return false; }
    if (!BeginDataAction() || !contentModel_) return false;
    refreshingContentModel_ = true;
    const bool changed = contentModel_->ShowHistoryContext(state_.SelectedIndex(), sortMode);
    refreshingContentModel_ = false;
    if (changed) SyncHistoryContextView();
    return changed;
} catch (const std::exception&) {
    refreshingContentModel_ = false;
    if (contentModel_) SyncHistoryContextView();
    SetActivityText(DataBusyText());
    return false;
}

bool MainWindow::ReturnFromHistoryContext() try {
    if (!contentModel_ || !contentModel_->InHistoryContext()) return false;
    pendingSearch_.reset();
    CancelSearchTimer();
    refreshingContentModel_ = true;
    const bool changed = contentModel_->ReturnFromHistoryContext();
    refreshingContentModel_ = false;
    if (changed) SyncHistoryContextView();
    return changed;
} catch (const std::exception&) {
    refreshingContentModel_ = false;
    if (contentModel_) SyncHistoryContextView();
    SetActivityText(DataBusyText());
    return true;
}

bool MainWindow::ShowHistoryContextMenu() {
    if (pendingSearch_) { ApplyPendingSearch(); return false; }
    if (!BeginDataAction()) return false;
    const auto item = GetSelectedItemMetadata();
    if (!item || !item->historyId) return false;
    auto bounds = ResolveListRowRect(state_.SelectedIndex());
    if (hwnd_ && listControl_ && ::IsWindow(listControl_))
        ::MapWindowPoints(listControl_, hwnd_, reinterpret_cast<POINT*>(&bounds), 2);
    const auto selected = ShowPopupMenu(bounds, {
        {kHistoryFirstContextMenuId, UiText(L"Browse near first capture\tCtrl+Enter", L"查看首次记录附近\tCtrl+Enter")},
        {kHistoryLastContextMenuId, UiText(L"Browse near latest activity", L"查看最近活动附近")},
    });
    if (selected == kHistoryFirstContextMenuId) return ShowSelectedHistoryContext(HistorySortMode::FirstCaptured);
    if (selected == kHistoryLastContextMenuId) return ShowSelectedHistoryContext(HistorySortMode::LastActivity);
    return true;
}

void MainWindow::SetSelectedIndex(const int index, const bool preserveScrollPosition) {
    const auto previousSelectedIndex = state_.SelectedIndex();
    state_.SetSelectedIndex(index);
    if (state_.SelectedIndex() == previousSelectedIndex) {
        SyncPreviewWindow();
        return;
    }
    SyncSelectionOnlyFromState(previousSelectedIndex, preserveScrollPosition);
    if (state_.ActiveTab() == PopupTab::Favorites) {
        const auto* selected = ResolveCachedRowAt(state_.SelectedIndex());
        if (selected != nullptr && selected->row.kind == ItemKind::Text) ScheduleFullListRepaint(true);
    }
}

void MainWindow::SetRowCount(int rowCount) {
    ClearResolvedRowCache();
    listView_.SetRowCount(rowCount);
    state_.SetSelectedIndex(listView_.SelectedIndex());
    SyncSelectionFromState();
}

void MainWindow::SetImagePreviewEnabled(bool enabled) {
    imagePreviewEnabled_ = enabled;
    SyncPreviewWindow();
}

void MainWindow::SetImageStoreRoot(std::wstring root) {
    imageStoreRoot_ = std::move(root);
    if (previewWindow_ != nullptr) {
        previewWindow_->SetImageStoreRoot(imageStoreRoot_);
    }
    InvalidateListControl();
    SyncPreviewWindow();
}

void MainWindow::SetAutoHideOnFocusLoss(const bool enabled) {
    autoHideOnFocusLoss_ = enabled;
}

void MainWindow::SetAutoFocusSearch(const bool enabled) {
    autoFocusSearch_ = enabled;
}

void MainWindow::SetHideAfterPaste(const bool enabled) {
    hideAfterPaste_ = enabled;
}

void MainWindow::SetPasteToTop(const bool enabled) {
    pasteToTop_ = enabled;
}

void MainWindow::SetListPresentation(const bool compactLayout, const bool showDetails) {
    compactListLayout_ = compactLayout;
    showListDetails_ = showDetails;
    EnsureListImageList();
    SyncListControl(true);
    InvalidateListControl();
}

void MainWindow::SetWindowMetrics(int width, int height, std::wstring anchorMode) {
    windowWidth_ = ClampPositive(width, windowWidth_);
    windowHeight_ = ClampPositive(height, windowHeight_);
    if (!anchorMode.empty()) {
        windowAnchorMode_ = std::move(anchorMode);
    }

    platformState_.lastCreateRequest = BuildCreateRequest(instance_);
    if (hwnd_ != nullptr && ::IsWindow(hwnd_) != FALSE) {
        ::SetWindowPos(
            hwnd_,
            nullptr,
            0,
            0,
            windowWidth_,
            windowHeight_,
            SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    }
}

bool MainWindow::AutoHideOnFocusLossEnabled() const noexcept {
    return autoHideOnFocusLoss_;
}

bool MainWindow::ExecuteSelectedHistoryItem(const bool moveToTop, const long long now) {
    return ExecuteSelectedItem(moveToTop, now);
}

bool MainWindow::ExecuteSelectedItem(const bool moveToTop, const long long now) try {
    if (!BeginDataAction()) return false;
    if (contentModel_ == nullptr) {
        return false;
    }

    const auto item = contentModel_->ActivePageItemAt(state_.SelectedIndex());
    if (!item.has_value()) {
        return false;
    }

    const bool popupWasVisible = state_.IsVisible();
    const HWND pasteTargetWindow = lastPasteTargetWindow_;
    const bool requiresWindowFocusHandoff = hwnd_ != nullptr && ::IsWindow(hwnd_) != FALSE;
    const bool shouldHideForPaste = popupWasVisible && (hideAfterPaste_ || requiresWindowFocusHandoff);
    if (shouldHideForPaste) {
        HidePopup();
        if (pasteTargetWindow != nullptr) {
            RestorePasteTargetWindow(pasteTargetWindow);
        }
    }

    if (shouldHideForPaste && requiresWindowFocusHandoff) {
        pendingPasteExecution_ = PendingPasteExecution{*item, moveToTop, now, true, popupWasVisible && !hideAfterPaste_};
        if (::PostMessageW(hwnd_, kExecutePendingPasteMessage, 0, 0) != FALSE) {
            return true;
        }

        pendingPasteExecution_.reset();
    }

    if (!ExecuteActiveItem(*item, moveToTop, now)) {
        if (shouldHideForPaste) {
            ShowPopup();
        }
        return false;
    }

    RefreshContentModel();
    if (shouldHideForPaste && popupWasVisible && !hideAfterPaste_) {
        ShowPopup();
    }
    return true;
} catch (const std::exception&) {
    SetActivityText(DataBusyText());
    return false;
}

std::optional<FavoriteItem> MainWindow::EditSelectedFavorite(FavoriteEditDialog& dialog) try {
    if (!BeginDataAction()) return std::nullopt;
    if (contentModel_ == nullptr) {
        return std::nullopt;
    }

    const auto item = contentModel_->ActivePageItemForEdit(state_.SelectedIndex());
    if (!item.has_value() || !item->favoriteId.has_value()) {
        return std::nullopt;
    }

    const auto edit = dialog.ShowModal(hwnd_, item->title, item->note, item->textContent, item->groupName, item->kind,
        contentModel_->AvailableFavoriteGroups());
    if (!edit.has_value()) {
        return std::nullopt;
    }

    auto updated = contentModel_->UpdateFavoriteById(
        *item->favoriteId,
        edit->title,
        edit->note,
        edit->textContent,
        edit->groupName);
    if (!updated.has_value()) {
        return std::nullopt;
    }

    RefreshContentModel();
    SyncSelectionFromState();
    return updated;
} catch (const std::exception&) {
    SetActivityText(DataBusyText());
    return std::nullopt;
}

std::optional<FavoriteToggleResult> MainWindow::ToggleFavoriteOnSelectedHistoryItem(const long long now) try {
    if (!BeginDataAction()) return std::nullopt;
    if (contentModel_ == nullptr) {
        return std::nullopt;
    }

    auto result = contentModel_->ToggleFavoriteFromHistoryAt(state_.SelectedIndex(), now);
    if (result.has_value()) {
        RefreshContentModel();
    }

    return result;
} catch (const std::exception&) {
    SetActivityText(DataBusyText());
    return std::nullopt;
}

std::optional<HistoryItem> MainWindow::TogglePinnedOnSelectedHistoryItem(const long long now) try {
    if (!BeginDataAction()) return std::nullopt;
    if (contentModel_ == nullptr || state_.ActiveTab() == PopupTab::Favorites) {
        return std::nullopt;
    }

    auto updated = contentModel_->TogglePinnedHistoryAt(state_.SelectedIndex(), now);
    if (!updated.has_value()) {
        return std::nullopt;
    }

    HandleListPointerLeave();
    RefreshContentModel();
    if (!contentModel_->IsAsync()) {
        state_.SetSelectedIndex(ResolveActiveHistoryIndex(updated->id));
        SyncSelectionFromState(false);
    }
    return updated;
} catch (const std::exception&) {
    SetActivityText(DataBusyText());
    return std::nullopt;
}

bool MainWindow::DeleteSelectedHistoryItem() try {
    if (!BeginDataAction()) return false;
    if (contentModel_ == nullptr || state_.ActiveTab() == PopupTab::Favorites) {
        return false;
    }

    if (!contentModel_->DeleteHistoryAt(state_.SelectedIndex())) {
        return false;
    }

    RefreshContentModel();
    SyncSelectionFromState(true);
    return true;
} catch (const std::exception&) {
    SetActivityText(DataBusyText());
    return false;
}

bool MainWindow::DeleteSelectedFavorite() try {
    if (!BeginDataAction()) return false;
    if (contentModel_ == nullptr || state_.ActiveTab() != PopupTab::Favorites) {
        return false;
    }

    if (!contentModel_->DeleteFavoriteAt(state_.SelectedIndex())) {
        return false;
    }

    RefreshContentModel();
    SyncSelectionFromState(true);
    return true;
} catch (const std::exception&) {
    SetActivityText(DataBusyText());
    return false;
}

std::optional<ActivePageItemMetadata> MainWindow::GetSelectedItemMetadata() const {
    if (contentModel_ == nullptr) {
        return std::nullopt;
    }

    return contentModel_->ActivePageItemAt(state_.SelectedIndex());
}

void MainWindow::AttachContentModel(MainWindowContentModel* contentModel) {
    if (contentModel_ != nullptr && contentModel_ != contentModel) {
        contentModel_->SetRefreshObserver({});
    }

    contentModel_ = contentModel;
    ClearResolvedRowCache();
    if (contentModel_ != nullptr) {
        contentModel_->SetRefreshObserver([this] { HandleContentModelRefreshed(); },
            [this] { SyncPreviewWindow(); },
            [this](int first, int last) {
                // Use the live native bounds, not a stale cache hint. A partially
                // visible row still needs paint, as does an unknown viewport.
                RECT client{};
                if (!refreshingContentModel_ && listView_.RowCount() == contentModel_->RowCount() &&
                    ::GetClientRect(listControl_, &client) && RectHasArea(client)) {
                    const auto top = ResolveListRowRect(first);
                    const auto bottom = ResolveListRowRect(last);
                    if ((RectHasArea(top) && top.top >= client.bottom) ||
                        (RectHasArea(bottom) && bottom.bottom <= client.top)) {
                        PruneResolvedHistoryRows(first, last);
                        SyncPreviewWindow(); // A preview can arrive in the same batch.
                        return;
                    }
                }
                HandleContentModelRefreshed();
            });
    }

    RefreshContentModel();
    SyncSelectionFromState();
    SyncSearchControl();
}

void MainWindow::AttachPreviewWindow(PreviewWindow* previewWindow) {
    previewWindow_ = previewWindow;
    if (previewWindow_ != nullptr) {
        previewWindow_->SetImageStoreRoot(imageStoreRoot_);
    }
    SyncPreviewWindow();
}

bool MainWindow::RouteControlNotification(
    const HWND control,
    const UINT notificationCode,
    const long long now,
    const LPARAM notificationParam) {
    return RouteControlNotification(control, notificationCode, now, pasteToTop_, notificationParam);
}

bool MainWindow::RouteControlNotification(
    const HWND control,
    const UINT notificationCode,
    const long long now,
    const bool moveToTop,
    const LPARAM notificationParam) {
    if (control == nullptr) {
        return false;
    }

    if (control == searchEdit_ && notificationCode == EN_CHANGE) {
        if (syncingSearchControl_) {
            return true;
        }

        ScheduleSearch(platformHooks_.readControlText ? platformHooks_.readControlText(control)
                                                      : ReadTextControlValue(control));
        return true;
    }

    if (control != listControl_) {
        return false;
    }

    if (syncingListControl_) {
        return true;
    }

    if (pendingSearch_ && (notificationCode == NM_CLICK || notificationCode == NM_DBLCLK || notificationCode == NM_RCLICK)) {
        ApplyPendingSearch();
        return true;
    }

    if (notificationCode == LVN_GETDISPINFO || notificationCode == LVN_ODCACHEHINT) {
        return HandleListDataNotification(notificationParam);
    }

    if (notificationCode == LVN_ITEMCHANGED && notificationParam != 0) {
        const auto* notification = reinterpret_cast<const NMLISTVIEW*>(notificationParam);
        if (notification != nullptr && (notification->uChanged & LVIF_STATE) != 0U) {
            if ((notification->uNewState & LVIS_SELECTED) == 0U) {
                return true;
            }

            if (notification->iItem >= 0) {
                if (notification->iItem == state_.SelectedIndex()) {
                    return true;
                }

                SetSelectedIndex(notification->iItem, true);
                return true;
            }
        }
    }

    if (notificationCode == NM_RCLICK && notificationParam != 0) {
        const auto* notification = reinterpret_cast<const NMITEMACTIVATE*>(notificationParam);
        if (notification->iItem < 0) return false;
        SetSelectedIndex(notification->iItem, true);
        return ShowHistoryContextMenu();
    }

    if (notificationCode == NM_CLICK && notificationParam != 0) {
        const auto* notification = reinterpret_cast<const NMITEMACTIVATE*>(notificationParam);
        if (notification != nullptr && notification->iItem >= 0) {
            SetSelectedIndex(notification->iItem, true);
            if (TryHandleListRowActionClick(*notification, now)) {
                return true;
            }
            return true;
        }
    }

    if (notificationCode != LVN_ITEMCHANGED &&
        notificationCode != LBN_SELCHANGE &&
        notificationCode != NM_DBLCLK &&
        notificationCode != LBN_DBLCLK) {
        return false;
    }

    const auto selectedIndex = platformHooks_.readListSelection ? platformHooks_.readListSelection(control)
                                                                : ReadListSelectionValue(control);
    if (selectedIndex == state_.SelectedIndex() && notificationCode != NM_DBLCLK && notificationCode != LBN_DBLCLK) {
        return true;
    }
    SetSelectedIndex(selectedIndex, true);

    if (notificationCode == LVN_ITEMCHANGED || notificationCode == LBN_SELCHANGE) {
        return true;
    }

    if (notificationCode == NM_DBLCLK || notificationCode == LBN_DBLCLK) {
        return ExecuteSelectedItem(moveToTop, now);
    }

    return false;
}

void MainWindow::HandleListPointerMove(const POINT point) {
    if (listControl_ == nullptr || ::IsWindow(listControl_) == FALSE) {
        return;
    }

    LVHITTESTINFO hitTest{};
    hitTest.pt = point;
    const auto rowIndex = ListView_HitTest(listControl_, &hitTest);
    auto nextActionId = RowActionId(RowAction::None);

    if (dataActionsEnabled_ && rowIndex >= 0 && contentModel_ != nullptr) {
        const auto* cached = ResolveCachedRowAt(rowIndex);
        const auto rowRect = ResolveListRowRect(rowIndex);
        if (cached != nullptr && cached->item.has_value() && RectHasArea(rowRect)) {
            RECT cardRect = rowRect;
            ::InflateRect(&cardRect, -kRowOuterPadding, -4);
            nextActionId = RowActionId(ResolveRowActionAtPoint(BuildRowActionButtons(cardRect, *cached->item), point));
        }
    }

    if (hoveredRowIndex_ == rowIndex && hoveredRowActionId_ == nextActionId) {
        return;
    }

    const auto previousHoveredRowIndex = hoveredRowIndex_;
    hoveredRowIndex_ = rowIndex;
    hoveredRowActionId_ = nextActionId;

    if (!listTrackingMouseLeave_) {
        TRACKMOUSEEVENT trackMouseEvent{};
        trackMouseEvent.cbSize = sizeof(trackMouseEvent);
        trackMouseEvent.dwFlags = TME_LEAVE;
        trackMouseEvent.hwndTrack = listControl_;
        if (::TrackMouseEvent(&trackMouseEvent) != FALSE) {
            listTrackingMouseLeave_ = true;
        }
    }

    InvalidateListControl(ResolveListInvalidationBounds(previousHoveredRowIndex, hoveredRowIndex_));
}

void MainWindow::HandleListPointerLeave() {
    listTrackingMouseLeave_ = false;
    if (hoveredRowIndex_ == -1 && hoveredRowActionId_ == RowActionId(RowAction::None)) {
        return;
    }

    const auto previousHoveredRowIndex = hoveredRowIndex_;
    hoveredRowIndex_ = -1;
    hoveredRowActionId_ = RowActionId(RowAction::None);
    InvalidateListControl(ResolveListInvalidationBounds(previousHoveredRowIndex, hoveredRowIndex_));
}

RECT MainWindow::ResolveListRowRect(const int index) const {
    RECT rowRect{};
    if (listControl_ == nullptr || ::IsWindow(listControl_) == FALSE || index < 0) {
        return rowRect;
    }

    if (ListView_GetItemRect(listControl_, index, &rowRect, LVIR_BOUNDS) == FALSE) {
        return RECT{};
    }

    return rowRect;
}

RECT MainWindow::ResolveListHoverInvalidationRect(const int index) const {
    auto rowRect = ResolveListRowRect(index);
    if (!RectHasArea(rowRect) || contentModel_ == nullptr) {
        return rowRect;
    }

    const auto* row = ResolveCachedRowAt(index);
    if (row == nullptr || row->row.kind != ItemKind::Image) {
        return rowRect;
    }

    RECT cardRect = rowRect;
    ::InflateRect(&cardRect, -kRowOuterPadding, -4);
    const auto contentLeft = cardRect.left + kRowInnerPadding + CurrentPreviewImageSize() + 12;
    rowRect.left = std::clamp(contentLeft, rowRect.left, rowRect.right);
    return rowRect;
}

std::optional<RECT> MainWindow::ResolveListInvalidationBounds(const int firstIndex, const int secondIndex) const {
    const auto firstRect = ResolveListHoverInvalidationRect(firstIndex);
    const auto secondRect = ResolveListHoverInvalidationRect(secondIndex);
    const auto firstValid = RectHasArea(firstRect);
    const auto secondValid = RectHasArea(secondRect);

    if (!firstValid && !secondValid) {
        return std::nullopt;
    }

    if (!firstValid) {
        return secondRect;
    }

    if (!secondValid) {
        return firstRect;
    }

    RECT invalidationRect{};
    ::UnionRect(&invalidationRect, &firstRect, &secondRect);
    return invalidationRect;
}

void MainWindow::InvalidateListControl(const std::optional<RECT> bounds) const {
    if (listControl_ == nullptr) {
        return;
    }

    const MainWindowInvalidateRequest request{listControl_, bounds, false};
    if (platformHooks_.invalidateControl) {
        platformHooks_.invalidateControl(request);
        return;
    }

    if (::IsWindow(listControl_) != FALSE) {
        ApplyInvalidateRequest(request);
    }
}

std::optional<UINT> MainWindow::ShowPopupMenu(
    const RECT& bounds,
    const std::vector<MainWindowPopupMenuItem>& items) const {
    if (items.empty()) {
        return std::nullopt;
    }

    POINT anchor{bounds.left, bounds.bottom};
    if (hwnd_ != nullptr && ::IsWindow(hwnd_) != FALSE) {
        ::ClientToScreen(hwnd_, &anchor);
    }

    MainWindowPopupMenuRequest request{};
    request.owner = hwnd_;
    request.anchor = anchor;
    request.items = items;
    if (platformHooks_.showPopupMenu) {
        return platformHooks_.showPopupMenu(request);
    }

    if (hwnd_ == nullptr || ::IsWindow(hwnd_) == FALSE) {
        return std::nullopt;
    }

    const auto menu = ::CreatePopupMenu();
    if (menu == nullptr) {
        return std::nullopt;
    }

    for (const auto& item : items) {
        UINT flags = MF_STRING;
        flags |= item.checked ? MF_CHECKED : MF_UNCHECKED;
        flags |= item.enabled ? MF_ENABLED : MF_GRAYED;
        ::AppendMenuW(menu, flags, item.id, item.label.c_str());
    }

    const auto selectedCommand = ::TrackPopupMenu(
        menu,
        TPM_LEFTALIGN | TPM_TOPALIGN | TPM_NONOTIFY | TPM_RETURNCMD,
        anchor.x,
        anchor.y,
        0,
        hwnd_,
        nullptr);
    ::DestroyMenu(menu);
    if (selectedCommand == 0) {
        return std::nullopt;
    }

    return static_cast<UINT>(selectedCommand);
}

int MainWindow::ResolveActiveHistoryIndex(const long long historyId) const {
    if (contentModel_ == nullptr) {
        return state_.SelectedIndex();
    }

    if (contentModel_->IsAsync()) {
        // Pinning must not enumerate (and implicitly load) the entire history.
        for (const auto& cached : resolvedRowCache_) {
            if (cached.second.item && cached.second.item->historyId == historyId) return cached.first;
        }
        return state_.SelectedIndex();
    }

    for (int index = 0; index < contentModel_->RowCount(); ++index) {
        const auto item = contentModel_->ActivePageItemAt(index);
        if (item.has_value() && item->historyId.has_value() && *item->historyId == historyId) {
            return index;
        }
    }

    return state_.SelectedIndex();
}

bool MainWindow::TryHandleListRowActionClick(const NMITEMACTIVATE& notification, const long long now) {
    if (contentModel_ == nullptr || notification.iItem < 0) {
        return false;
    }

    const auto item = contentModel_->ActivePageItemAt(notification.iItem);
    const auto rowRect = ResolveListRowRect(notification.iItem);
    if (!item.has_value() || !RectHasArea(rowRect)) {
        return false;
    }

    RECT cardRect = rowRect;
    ::InflateRect(&cardRect, -kRowOuterPadding, -4);
    const auto action = ResolveRowActionAtPoint(BuildRowActionButtons(cardRect, *item), notification.ptAction);
    if (action == RowAction::None) {
        return false;
    }

    bool handled = false;
    switch (action) {
        case RowAction::ShowHistoryContext:
            handled = ShowHistoryContextMenu();
            break;
        case RowAction::ToggleFavorite:
            handled = ToggleFavoriteOnSelectedHistoryItem(now).has_value();
            break;
        case RowAction::TogglePin:
            if (item->favoriteId) {
                try {
                    if (BeginDataAction() && contentModel_->SetFavoritePinned(*item->favoriteId, !item->pinned)) {
                        RefreshContentModel();
                    }
                } catch (const std::exception&) {
                    SetActivityText(DataBusyText());
                }
                handled = true;
            } else {
                handled = TogglePinnedOnSelectedHistoryItem(now).has_value();
            }
            break;
        case RowAction::DeleteHistory:
            handled = DeleteSelectedHistoryItem();
            break;
        case RowAction::EditFavorite: {
            FavoriteEditDialog dialog(callbacks_.presentFavoriteEditDialog);
            handled = EditSelectedFavorite(dialog).has_value();
            break;
        }
        case RowAction::DeleteFavorite:
            handled = DeleteSelectedFavorite();
            break;
        case RowAction::None:
        default:
            handled = false;
            break;
    }

    if (handled) {
        HandleListPointerLeave();
    }
    return handled;
}

bool MainWindow::RoutePointerUp(const POINT point, const long long now) {
    if (!state_.IsVisible()) return false;
    const auto client = ResolveClientRect();
    const RECT searchFrame{kControlMargin, kTitleBarHeight + kControlGap,
        client.right - kControlMargin, kTitleBarHeight + kControlGap + kSearchHeight};
    if (PointInBounds(searchFrame, point)) {
        FocusSearch();
        return true;
    }
    const auto clientRect = ResolveClientRect();
    const auto headerLayout = BuildHeaderLayout(clientRect);
    if (contentModel_ && contentModel_->InHistoryContext() && PointInBounds(HistoryContextBackRect(clientRect), point))
        return ReturnFromHistoryContext();
    if (state_.ActiveTab() == PopupTab::Favorites && contentModel_ != nullptr) {
        const auto showGroupChip = ShouldShowFavoriteGroupChip(contentModel_);
        const auto toolbarLayout = BuildFavoriteToolbarLayout(clientRect, headerLayout, true, showGroupChip);
        const auto toolbarAction = ResolveFavoriteToolbarAction(
            toolbarLayout,
            point);
        switch (toolbarAction) {
            case FavoriteToolbarAction::OpenGroupMenu: {
                const auto groups = contentModel_->AvailableFavoriteGroups();
                if (groups.empty()) {
                    return false;
                }

                std::vector<MainWindowPopupMenuItem> items;
                items.push_back(MainWindowPopupMenuItem{
                    kFavoriteGroupMenuAllId,
                    UiText(L"All groups", L"全部分组"),
                    contentModel_->FavoriteGroupFilter().empty(),
                    true});
                for (size_t index = 0; index < groups.size(); ++index) {
                    items.push_back(MainWindowPopupMenuItem{
                        static_cast<UINT>(kFavoriteGroupMenuBaseId + index),
                        groups[index],
                        contentModel_->FavoriteGroupFilter() == groups[index],
                        true});
                }

                const auto selectedCommand = ShowPopupMenu(toolbarLayout.groupFilterChip, items);
                if (!selectedCommand.has_value()) {
                    return false;
                }

                if (*selectedCommand == kFavoriteGroupMenuAllId) {
                    contentModel_->SetFavoriteGroupFilter(L"");
                } else {
                    const auto groupIndex = static_cast<size_t>(*selectedCommand - kFavoriteGroupMenuBaseId);
                    if (groupIndex < groups.size()) {
                        contentModel_->SetFavoriteGroupFilter(groups[groupIndex]);
                    }
                }
                ApplyFocusTarget();
                return true;
            }
            case FavoriteToolbarAction::OpenSortMenu: {
                std::vector<MainWindowPopupMenuItem> items;
                items.push_back(MainWindowPopupMenuItem{
                    kFavoriteSortUpdatedMenuId,
                    UiText(L"Updated", L"最近更新"),
                    contentModel_->FavoriteSortModeSelection() == FavoriteSortMode::RecentUpdated,
                    true});
                items.push_back(MainWindowPopupMenuItem{
                    kFavoriteSortUsedMenuId,
                    UiText(L"Most used", L"最常使用"),
                    contentModel_->FavoriteSortModeSelection() == FavoriteSortMode::RecentlyUsed,
                    true});

                const auto selectedCommand = ShowPopupMenu(toolbarLayout.sortChip, items);
                if (!selectedCommand.has_value()) {
                    return false;
                }

                if (*selectedCommand == kFavoriteSortUpdatedMenuId) {
                    contentModel_->SetFavoriteSortMode(FavoriteSortMode::RecentUpdated);
                } else if (*selectedCommand == kFavoriteSortUsedMenuId) {
                    contentModel_->SetFavoriteSortMode(FavoriteSortMode::RecentlyUsed);
                }
                ApplyFocusTarget();
                return true;
            }
            case FavoriteToolbarAction::None:
            default:
                break;
        }
    }

    const auto action = ResolveHeaderAction(headerLayout, point, state_.ActiveTab());
    switch (action) {
        case HeaderAction::ShowHistory:
            SwitchTab(PopupTab::History);
            ApplyFocusTarget();
            return true;
        case HeaderAction::ShowImages:
            SwitchTab(PopupTab::Images);
            ApplyFocusTarget();
            return true;
        case HeaderAction::ShowFavorites:
            SwitchTab(PopupTab::Favorites);
            ApplyFocusTarget();
            return true;
        case HeaderAction::None:
        default:
            return false;
    }
}

HWND MainWindow::Handle() const noexcept {
    return hwnd_;
}

const PopupState& MainWindow::State() const noexcept {
    return state_;
}

const ListViewAdapter& MainWindow::ListAdapter() const noexcept {
    return listView_;
}

const MainWindowPlatformState& MainWindow::PlatformState() const noexcept {
    return platformState_;
}

MainWindowContentModel* MainWindow::ContentModel() const noexcept {
    return contentModel_;
}

MainWindowClassRequest MainWindow::BuildClassRequest(HINSTANCE instance) const {
    MainWindowClassRequest request;
    request.instance = instance;
    request.windowProcedure = DefWindowProcW;
    return request;
}

MainWindowCreateRequest MainWindow::BuildCreateRequest(HINSTANCE instance) const {
    MainWindowCreateRequest request;
    request.instance = instance;
    request.width = ClampPositive(windowWidth_, request.width);
    request.height = ClampPositive(windowHeight_, request.height);
    return request;
}

MainWindowChildControlRequest MainWindow::BuildSearchControlRequest() const {
    const auto createRequest = platformState_.lastCreateRequest.value_or(BuildCreateRequest(instance_));

    MainWindowChildControlRequest request;
    request.instance = instance_;
    request.parent = hwnd_;
    request.className = L"EDIT";
    request.style = WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL;
    request.exStyle = 0;
    request.x = kControlMargin + kSearchInset;
    request.y = kTitleBarHeight + kControlGap + kSearchInset;
    request.width = std::max(0, createRequest.width - (kControlMargin + kSearchInset) * 2);
    request.height = kSearchHeight - 2 * kSearchInset;
    request.controlId = kSearchControlId;
    return request;
}

MainWindowChildControlRequest MainWindow::BuildListControlRequest() const {
    const auto createRequest = platformState_.lastCreateRequest.value_or(BuildCreateRequest(instance_));

    MainWindowChildControlRequest request;
    request.instance = instance_;
    request.parent = hwnd_;
    request.className = WC_LISTVIEWW;
    request.style =
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_VSCROLL | LVS_REPORT | LVS_SINGLESEL | LVS_SHOWSELALWAYS | LVS_OWNERDATA |
        LVS_NOCOLUMNHEADER | LVS_SHAREIMAGELISTS;
    request.exStyle = 0;
    request.x = kControlMargin;
    request.y = kTitleBarHeight + (kControlGap * 2) + kSearchHeight;
    request.width = std::max(0, createRequest.width - (kControlMargin * 2));
    request.height = std::max(0, createRequest.height - request.y - kControlMargin);
    request.controlId = kListControlId;
    return request;
}

MainWindowVisibilityRequest MainWindow::BuildVisibilityRequest(const MainWindowShowRequest& request) const {
    MainWindowVisibilityRequest visibilityRequest;
    visibilityRequest.window = hwnd_;
    visibilityRequest.insertAfter = HWND_TOPMOST;
    const auto createRequest = platformState_.lastCreateRequest.value_or(BuildCreateRequest(instance_));
    const bool useCursorAnchor =
        static_cast<bool>(platformHooks_.readCursorPosition) ||
        static_cast<bool>(platformHooks_.resolveWorkAreaForPoint) ||
        !platformHooks_.resolveWorkArea;
    const auto anchorPoint = useCursorAnchor ? ResolveAnchorPoint() : std::optional<POINT>{};
    const auto workArea = ResolveAnchorWorkArea(anchorPoint);
    const auto width = ClampPositive(createRequest.width, 420);
    const auto height = ClampPositive(createRequest.height, 640);
    const auto anchorMode = NormalizeAnchorMode(windowAnchorMode_);
    const auto clampAxis = [](const int value, const int size, const int minValue, const int maxValue) {
        const auto maxPosition = std::max(minValue, maxValue - size);
        return std::clamp(value, minValue, maxPosition);
    };

    visibilityRequest.width = width;
    visibilityRequest.height = height;
    visibilityRequest.x = workArea.left;
    visibilityRequest.y = workArea.top;

    if (anchorPoint.has_value()) {
        auto anchorX = anchorPoint->x + kPopupCursorGap;
        auto anchorY = anchorPoint->y + kPopupCursorGap;
        if (anchorMode == L"top_right" || anchorMode == L"bottom_right") {
            anchorX = anchorPoint->x - width - kPopupCursorGap;
        }
        if (anchorMode == L"bottom_left" || anchorMode == L"bottom_right") {
            anchorY = anchorPoint->y - height - kPopupCursorGap;
        }

        visibilityRequest.x = clampAxis(anchorX, width, workArea.left, workArea.right);
        visibilityRequest.y = clampAxis(anchorY, height, workArea.top, workArea.bottom);
    } else if (anchorMode == L"top_right") {
        visibilityRequest.x = workArea.right - width;
    } else if (anchorMode == L"bottom_left") {
        visibilityRequest.y = workArea.bottom - height;
    } else if (anchorMode != L"top_left") {
        visibilityRequest.x = workArea.right - width;
        visibilityRequest.y = workArea.bottom - height;
    }

    visibilityRequest.setWindowPosFlags = SWP_SHOWWINDOW;
    if (!request.activate) {
        visibilityRequest.setWindowPosFlags |= SWP_NOACTIVATE;
    }

    return visibilityRequest;
}

MainWindowVisibilityRequest MainWindow::BuildHideRequest() const {
    MainWindowVisibilityRequest request;
    request.window = hwnd_;
    request.setWindowPosFlags = SWP_NOZORDER | SWP_NOMOVE | SWP_NOSIZE | SWP_HIDEWINDOW | SWP_NOACTIVATE;
    return request;
}

std::vector<ListViewRow> MainWindow::BuildActiveRows() const {
    std::vector<ListViewRow> rows;
    if (contentModel_ == nullptr) {
        return rows;
    }

    const auto rowCount = contentModel_->RowCount();
    rows.reserve(static_cast<size_t>(rowCount));
    for (int index = 0; index < rowCount; ++index) {
        const auto item = contentModel_->ActivePageItemAt(index);
        if (!item.has_value()) {
            rows.push_back(ListViewRow{L"", L""});
            continue;
        }

        rows.push_back(ListViewRow{
            DisplayTextForItem(*item, !state_.Search().empty()),
            DetailTextForItem(*item, !state_.Search().empty(), contentModel_->Request().historySortMode),
            item->kind,
            item->imageRelPath,
            item->thumbRelPath,
        });
    }

    return rows;
}

void MainWindow::ClearResolvedRowCache() const {
    resolvedRowCache_.clear();
    resolvedRowCacheOrder_.clear();
}

void MainWindow::PruneResolvedHistoryRows(int firstChanged, int lastChanged) const {
    // With no replacement range, keep only matching resident rows. A new page
    // invalidates its entire range even when identical IDs are reused.
    const auto stale = [&](int index) {
        const auto row = resolvedRowCache_.find(index);
        if (row == resolvedRowCache_.end()) return true;
        const auto& item = row->second.item;
        if ((index < firstChanged || index > lastChanged) && item && item->historyId &&
            contentModel_->IsHistoryItemResident(index, *item->historyId)) return false;
        resolvedRowCache_.erase(row);
        return true;
    };
    auto& order = resolvedRowCacheOrder_;
    order.erase(std::remove_if(order.begin(), order.end(), stale), order.end());
}

const MainWindow::CachedResolvedRow* MainWindow::ResolveCachedRowAt(const int index) const {
    if (index < 0 || index >= listView_.RowCount()) {
        return nullptr;
    }

    if (const auto cachedIt = resolvedRowCache_.find(index); cachedIt != resolvedRowCache_.end()) {
        return &cachedIt->second;
    }

    CachedResolvedRow cached;
    if (index < static_cast<int>(listView_.Rows().size())) {
        cached.row = listView_.Rows()[static_cast<size_t>(index)];
    } else {
        if (contentModel_ == nullptr) return nullptr;
        auto item = contentModel_->ActivePageItemAt(index);
        if (!item) return nullptr;
        cached.row = {DisplayTextForItem(*item, !state_.Search().empty()),
                      DetailTextForItem(*item, !state_.Search().empty(), contentModel_->Request().historySortMode), item->kind,
                      item->imageRelPath, item->thumbRelPath};
        // Row actions need identity and flags, never the clipboard payload.
        std::wstring{}.swap(item->textContent);
        std::wstring{}.swap(item->title);
        std::wstring{}.swap(item->note);
        std::wstring{}.swap(item->searchPreview);
        cached.item = std::move(item);
    }

    auto inserted = resolvedRowCache_.emplace(index, std::move(cached));
    resolvedRowCacheOrder_.push_back(index);
    while (resolvedRowCache_.size() > kResolvedRowCacheLimit && !resolvedRowCacheOrder_.empty()) {
        resolvedRowCache_.erase(resolvedRowCacheOrder_.front());
        resolvedRowCacheOrder_.pop_front();
    }
    return &inserted.first->second;
}

void MainWindow::HandleContentModelRefreshed() {
    if (refreshingContentModel_) {
        return;
    }

    const auto previousRowCount = listView_.RowCount();
    if (contentModel_ && !contentModel_->LastError().empty()) {
        SetActivityText(HistoryLoadErrorText());
    } else if (activityText_ == HistoryLoadErrorText()) {
        SetActivityText(L"");
    }
    ClearResolvedRowCache();
    SyncListViewFromContentModel();
    const auto restoredIndex = contentModel_ ? contentModel_->TakeRestoredHistoryIndex() : std::nullopt;
    if (restoredIndex) state_.SetSelectedIndex(*restoredIndex);
    if (contentModel_ != nullptr && contentModel_->IsAsync()) {
        if (restoredIndex || previousRowCount != listView_.RowCount()) {
            // Native count/selection changes can emit cache hints synchronously. Queue the
            // selected preview before a speculative neighbour occupies the single worker.
            deferringViewportPrefetch_ = true;
            SyncSelectionFromState(!restoredIndex);
            deferringViewportPrefetch_ = false;
            if (listControl_ != nullptr && ::IsWindow(listControl_)) {
                const auto top = std::max(0, ListView_GetTopIndex(listControl_));
                contentModel_->PrimeVisibleRange(top, top + std::max(1, ListView_GetCountPerPage(listControl_)));
            }
        } else {
            SyncPreviewWindow();
        }
        ScheduleFullListRepaint();
    } else {
        SyncSelectionFromState();
        ScheduleFullListRepaint(true);
    }
    if (restoredIndex && contentModel_ && contentModel_->InHistoryContext() &&
        listControl_ && ::IsWindow(listControl_)) {
        const auto visible = std::max(1, ListView_GetCountPerPage(listControl_));
        RECT row{};
        if (ListView_GetItemRect(listControl_, *restoredIndex, &row, LVIR_BOUNDS)) {
            ListView_Scroll(listControl_, 0, row.top - (visible / 2) * (row.bottom - row.top));
            const auto top = std::max(0, ListView_GetTopIndex(listControl_));
            contentModel_->PrimeVisibleRange(top, top + visible);
        }
    }
    if (hwnd_ != nullptr) {
        ::InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

void MainWindow::EnsureListImageList() {
    if (listControl_ == nullptr) {
        return;
    }

    const auto rowMetricHeight = CurrentRowMetricHeight();
    if (listRowImageList_ != nullptr) {
        int imageWidth = 0;
        int imageHeight = 0;
        if (ImageList_GetIconSize(listRowImageList_, &imageWidth, &imageHeight) != FALSE &&
            imageWidth == kRowMetricImageWidth &&
            imageHeight == rowMetricHeight) {
            return;
        }

    }

    // The small image list is only used to keep the report-view row height large enough
    // for our custom cards. Keeping it 1px wide avoids the empty icon lane on the left.
    const auto replacement = ::ImageList_Create(kRowMetricImageWidth, rowMetricHeight, ILC_COLOR32 | ILC_MASK, 1, 1);
    if (replacement == nullptr) {
        return;
    }

    BITMAPINFO bitmapInfo{};
    bitmapInfo.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bitmapInfo.bmiHeader.biWidth = kRowMetricImageWidth;
    bitmapInfo.bmiHeader.biHeight = -rowMetricHeight;
    bitmapInfo.bmiHeader.biPlanes = 1;
    bitmapInfo.bmiHeader.biBitCount = 32;
    bitmapInfo.bmiHeader.biCompression = BI_RGB;

    void* pixels = nullptr;
    const auto bitmap = ::CreateDIBSection(nullptr, &bitmapInfo, DIB_RGB_COLORS, &pixels, nullptr, 0);
    if (bitmap == nullptr) {
        ::ImageList_Destroy(replacement);
        return;
    }

    if (pixels != nullptr) {
        const auto placeholderColor = static_cast<unsigned int>(kListSurface);
        std::fill_n(static_cast<unsigned int*>(pixels),
                    static_cast<size_t>(kRowMetricImageWidth * rowMetricHeight),
                    placeholderColor);
    }

    const auto added = ::ImageList_Add(replacement, bitmap, nullptr);
    ::DeleteObject(bitmap);
    if (added == -1) {
        ::ImageList_Destroy(replacement);
        return;
    }

    const auto previousTopIndex = std::max(0, ListView_GetTopIndex(listControl_));
    const auto hasItems = ListView_GetItemCount(listControl_) > 0;
    const auto oldImageList = listRowImageList_;
    const auto wasSyncing = syncingListControl_;
    syncingListControl_ = true;
    ::SendMessageW(listControl_, WM_SETREDRAW, FALSE, 0);
    if (hasItems) {
        // Report-view scrolling is quantized to whole rows. Changing the image
        // height while scrolled preserves the old pixel origin, leaving a
        // remainder that neither SB_TOP nor LVM_SCROLL can remove afterwards.
        // Reach the old origin before changing metrics, then restore the row.
        ::SendMessageW(listControl_, WM_VSCROLL, SB_TOP, 0);
    }
    listRowImageList_ = replacement;
    ListView_SetImageList(listControl_, replacement, LVSIL_SMALL);
    if (oldImageList != nullptr) ::ImageList_Destroy(oldImageList);
    if (hasItems && previousTopIndex > 0) {
        RECT firstRow{};
        if (ListView_GetItemRect(listControl_, 0, &firstRow, LVIR_BOUNDS)) {
            const auto newRowHeight = std::max<LONG>(1, firstRow.bottom - firstRow.top);
            ListView_Scroll(listControl_, 0, previousTopIndex * newRowHeight);
        }
    }
    ::SendMessageW(listControl_, WM_SETREDRAW, TRUE, 0);
    syncingListControl_ = wasSyncing;
    ScheduleFullListRepaint();
}

void MainWindow::LayoutChildControls() {
    if (hwnd_ == nullptr || ::IsWindow(hwnd_) == FALSE) return;
    RECT client{};
    if (::GetClientRect(hwnd_, &client) == FALSE) return;
    const auto width = std::max(0, static_cast<int>(client.right) - 2 * kControlMargin);
    const auto listTop = kTitleBarHeight + 2 * kControlGap + kSearchHeight;
    if (searchEdit_ != nullptr && ::IsWindow(searchEdit_)) {
        ::SetWindowPos(searchEdit_, nullptr, kControlMargin + kSearchInset, kTitleBarHeight + kControlGap + kSearchInset,
            std::max(0, width - 2 * kSearchInset), kSearchHeight - 2 * kSearchInset, SWP_NOZORDER | SWP_NOACTIVATE);
    }
    if (listControl_ != nullptr && ::IsWindow(listControl_)) {
        const auto viewport = CaptureListViewportSnapshot(listControl_);
        ::SetWindowPos(listControl_, nullptr, kControlMargin, listTop,
            width, std::max(0, static_cast<int>(client.bottom) - listTop - kControlMargin),
            SWP_NOZORDER | SWP_NOACTIVATE);
        RECT listClient{};
        ::GetClientRect(listControl_, &listClient);
        if (ListView_GetHeader(listControl_) != nullptr && Header_GetItemCount(ListView_GetHeader(listControl_)) > 0) {
            ListView_SetColumnWidth(listControl_, 0, std::max(0, static_cast<int>(listClient.right) - 8));
        }
        RestoreListViewportSnapshot(listControl_, viewport);
        ScheduleFullListRepaint();
    }
}

int MainWindow::CurrentRowMetricHeight() const noexcept {
    if (state_.ActiveTab() != PopupTab::Favorites) {
        return kDefaultRowMetricHeight;
    }

    if (compactListLayout_) {
        return kFavoriteCompactRowMetricHeight;
    }

    return showListDetails_ ? kFavoriteDetailedRowMetricHeight : kDefaultRowMetricHeight;
}

int MainWindow::CurrentPreviewImageSize() const noexcept {
    if (state_.ActiveTab() == PopupTab::Favorites && compactListLayout_) {
        return kFavoriteCompactPreviewImageSize;
    }

    return kDefaultPreviewImageSize;
}

void MainWindow::EnsureChildControls() {
    if (hwnd_ == nullptr) {
        return;
    }

    if (searchEdit_ == nullptr) {
        auto request = BuildSearchControlRequest();
        platformState_.lastSearchControlRequest = request;
        searchEdit_ = platformHooks_.createChildControl ? platformHooks_.createChildControl(request)
                                                        : CreateChildControlFromRequest(request);
        ApplyControlFont(searchEdit_);
        if (searchEdit_ && ::IsWindow(searchEdit_))
            ::SendMessageW(searchEdit_, EM_SETCUEBANNER, TRUE, reinterpret_cast<LPARAM>(UiText(L"Search clipboard…", L"搜索剪贴板…")));
    }

    if (listControl_ == nullptr) {
        auto request = BuildListControlRequest();
        platformState_.lastListControlRequest = request;
        listControl_ = platformHooks_.createChildControl ? platformHooks_.createChildControl(request)
                                                         : CreateChildControlFromRequest(request);
        ApplyControlFont(listControl_);
        if (listControl_ != nullptr && ::IsWindow(listControl_) != FALSE) {
            ::SetWindowSubclass(listControl_, ListControlSubclassProc, 2, reinterpret_cast<DWORD_PTR>(this));
            ListView_SetBkColor(listControl_, kListSurface);
            ListView_SetTextBkColor(listControl_, kListSurface);
            ListView_SetTextColor(listControl_, kRowPrimaryText);
            ListView_SetExtendedListViewStyle(listControl_, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
            EnsureListImageList();
            HideListHeaderWindow(listControl_);
        }
    }

    SyncSearchControl();
    SyncListControl();
}

void MainWindow::RefreshLanguage() {
    if (activityText_ == L"Clipboard data is busy. Please try again." || activityText_ == L"剪贴板数据正在处理中，请稍后重试。")
        activityText_ = DataBusyText();
    else if (activityText_ == L"Loading failed. F5 or reopen to retry." || activityText_ == L"加载失败，按 F5 或重新打开后重试。")
        activityText_ = HistoryLoadErrorText();
    ClearResolvedRowCache();
    if (searchEdit_ && ::IsWindow(searchEdit_))
        ::SendMessageW(searchEdit_, EM_SETCUEBANNER, TRUE,
            reinterpret_cast<LPARAM>(UiText(L"Search clipboard…", L"搜索剪贴板…")));
    SyncListViewFromContentModel();
    if (hwnd_ && ::IsWindow(hwnd_)) ::InvalidateRect(hwnd_, nullptr, FALSE);
    InvalidateListControl();
}

void MainWindow::RefreshContentModel() {
    if (contentModel_ == nullptr) {
        return;
    }

    ClearResolvedRowCache();
    refreshingContentModel_ = true;
    if (contentModel_->ActiveTab() != state_.ActiveTab()) {
        contentModel_->SwitchTab(state_.ActiveTab());
    } else if (contentModel_->Search() != state_.Search()) {
        if (platformHooks_.onSearchDispatch) platformHooks_.onSearchDispatch(state_.Search());
        contentModel_->SetSearch(state_.Search());
    } else {
        contentModel_->EnsureFresh();
    }
    refreshingContentModel_ = false;

    SyncListViewFromContentModel();
}

bool MainWindow::ExecuteActiveItem(const ActivePageItemMetadata& item, const bool moveToTop, const long long now) try {
    if (!BeginDataAction()) return false;
    if (contentModel_ == nullptr) {
        return false;
    }

    return contentModel_->ExecuteItem(item, moveToTop, now);
} catch (const std::exception&) {
    SetActivityText(DataBusyText());
    return false;
}

void MainWindow::ExecutePendingPaste() {
    if (!pendingPasteExecution_.has_value()) {
        return;
    }

    const auto execution = *pendingPasteExecution_;
    pendingPasteExecution_.reset();

    if (!ExecuteActiveItem(execution.item, execution.moveToTop, execution.now)) {
        if (execution.restorePopupOnFailure) {
            ShowPopup();
        }
        return;
    }

    RefreshContentModel();
    if (execution.restorePopupAfterSuccess) {
        ShowPopup();
    }
}

void MainWindow::SyncListViewFromContentModel() {
    if (contentModel_ == nullptr) {
        listView_.SetItems({});
    } else if (listControl_ != nullptr && ::IsWindow(listControl_) != FALSE) {
        listView_.SetVirtualRowCount(contentModel_->RowCount());
    } else {
        listView_.SetItems(BuildActiveRows());
    }
    if (hoveredRowIndex_ >= listView_.RowCount()) {
        hoveredRowIndex_ = -1;
        hoveredRowActionId_ = RowActionId(RowAction::None);
    }
    listView_.ApplySelectedIndex(state_.SelectedIndex());
    state_.SetSelectedIndex(listView_.SelectedIndex());
}

void MainWindow::SyncSearchControl() {
    if (searchEdit_ == nullptr) {
        return;
    }

    const MainWindowTextControlUpdate request{
        searchEdit_,
        pendingSearch_ ? *pendingSearch_ : state_.Search(),
    };

    syncingSearchControl_ = true;
    if (platformHooks_.setControlText) {
        platformHooks_.setControlText(request);
    } else {
        ApplyTextControlUpdate(request);
    }
    syncingSearchControl_ = false;
}

void MainWindow::SyncListControl(const bool preserveScrollPosition) {
    if (listControl_ == nullptr) {
        return;
    }

    const MainWindowListControlUpdate request{
        listControl_,
        listView_.Snapshot(),
        preserveScrollPosition,
    };

    syncingListControl_ = true;
    if (platformHooks_.syncListContent) {
        platformHooks_.syncListContent(request);
    } else {
        ApplyListControlUpdate(request);
    }
    syncingListControl_ = false;
}

void MainWindow::SyncSelectionOnlyFromState(const int previousSelectedIndex, const bool preserveScrollPosition) {
    listView_.ApplySelectedIndex(state_.SelectedIndex());
    state_.SetSelectedIndex(listView_.SelectedIndex());
    if (!TrySyncListControlSelectionOnly(previousSelectedIndex, preserveScrollPosition)) {
        SyncListControl(preserveScrollPosition);
    }
    SyncPreviewWindow();
}

bool MainWindow::TrySyncListControlSelectionOnly(
    const int previousSelectedIndex,
    const bool preserveScrollPosition) {
    if (listControl_ == nullptr || ::IsWindow(listControl_) == FALSE) {
        return false;
    }

    const auto rowCount = listView_.RowCount();
    if (ListView_GetItemCount(listControl_) != rowCount) {
        return false;
    }

    const auto before = preserveScrollPosition ? CaptureListViewportSnapshot(listControl_) : ListViewportSnapshot{};
    const auto selection = rowCount > 0
        ? std::clamp(listView_.SelectedIndex(), 0, rowCount - 1)
        : -1;

    syncingListControl_ = true;
    // A single-selection list transfers both states when selecting the target.
    if (selection < 0 || !(::GetWindowLongPtrW(listControl_, GWL_STYLE) & LVS_SINGLESEL)) {
        ListView_SetItemState(listControl_, -1, 0, LVIS_SELECTED | LVIS_FOCUSED);
    }
    if (selection >= 0) {
        ListView_SetItemState(
            listControl_,
            selection,
            LVIS_SELECTED | LVIS_FOCUSED,
            LVIS_SELECTED | LVIS_FOCUSED);
    }
    syncingListControl_ = false;

    if (preserveScrollPosition) {
        RestoreListViewportSnapshot(listControl_, before);
    } else if (selection >= 0) {
        ListView_EnsureVisible(listControl_, selection, FALSE);
        if (selection == 0 || ListView_GetTopIndex(listControl_) == 0) {
            NormalizeListTopOffset(listControl_, TopAlignment::AfterSelection);
        }
        NormalizeListTopOffset(listControl_);
    }

    InvalidateListRowNoErase(listControl_, previousSelectedIndex);
    InvalidateListRowNoErase(listControl_, selection);
    return true;
}

void MainWindow::SyncSelectionFromState(const bool preserveScrollPosition) {
    listView_.ApplySelectedIndex(state_.SelectedIndex());
    state_.SetSelectedIndex(listView_.SelectedIndex());
    SyncListControl(preserveScrollPosition);
    SyncPreviewWindow();
}

RECT MainWindow::BuildPreviewAnchorRect() const {
    RECT anchorRect{};
    if (listControl_ != nullptr && state_.SelectedIndex() >= 0) {
        RECT rowRect{};
        if (ListView_GetItemRect(listControl_, state_.SelectedIndex(), &rowRect, LVIR_BOUNDS)) {
            ::MapWindowPoints(listControl_, nullptr, reinterpret_cast<LPPOINT>(&rowRect), 2);
            return rowRect;
        }
    }

    if (hwnd_ != nullptr && ::GetWindowRect(hwnd_, &anchorRect) != FALSE) {
        return anchorRect;
    }

    return RECT{0, 0, 0, 0};
}

RECT MainWindow::ResolveClientRect() const {
    RECT clientRect{};
    if (hwnd_ != nullptr && ::IsWindow(hwnd_) != FALSE && ::GetClientRect(hwnd_, &clientRect) != FALSE) {
        return clientRect;
    }

    const auto createRequest = platformState_.lastCreateRequest.value_or(BuildCreateRequest(instance_));
    return RECT{0, 0, createRequest.width, createRequest.height};
}

std::optional<POINT> MainWindow::ResolveAnchorPoint() const {
    if (platformHooks_.readCursorPosition) {
        return platformHooks_.readCursorPosition();
    }

    POINT point{};
    if (::GetCursorPos(&point) != FALSE) {
        return point;
    }

    return std::nullopt;
}

RECT MainWindow::ResolveAnchorWorkArea(const std::optional<POINT>& anchorPoint) const {
    const bool hasCursorWorkAreaHooks =
        static_cast<bool>(platformHooks_.readCursorPosition) || static_cast<bool>(platformHooks_.resolveWorkAreaForPoint);
    if (!hasCursorWorkAreaHooks && platformHooks_.resolveWorkArea) {
        return platformHooks_.resolveWorkArea(hwnd_);
    }

    if (anchorPoint.has_value()) {
        if (platformHooks_.resolveWorkAreaForPoint) {
            if (const auto workArea = platformHooks_.resolveWorkAreaForPoint(*anchorPoint); workArea.has_value()) {
                return *workArea;
            }
        }

        MONITORINFO monitorInfo{};
        monitorInfo.cbSize = sizeof(monitorInfo);
        if (::GetMonitorInfoW(::MonitorFromPoint(*anchorPoint, MONITOR_DEFAULTTONEAREST), &monitorInfo) != FALSE) {
            return monitorInfo.rcWork;
        }
    }

    if (platformHooks_.resolveWorkArea) {
        return platformHooks_.resolveWorkArea(hwnd_);
    }

    const auto referenceWindow = ReadForegroundWindow() != nullptr ? ReadForegroundWindow() : hwnd_;
    MONITORINFO monitorInfo{};
    monitorInfo.cbSize = sizeof(monitorInfo);
    if (referenceWindow != nullptr &&
        ::GetMonitorInfoW(::MonitorFromWindow(referenceWindow, MONITOR_DEFAULTTONEAREST), &monitorInfo) != FALSE) {
        return monitorInfo.rcWork;
    }

    RECT workArea{};
    if (::SystemParametersInfoW(SPI_GETWORKAREA, 0, &workArea, 0) != FALSE) {
        return workArea;
    }

    return RECT{0, 0, 1920, 1080};
}

namespace {
LONG RowTitleRight(const RECT& card, LONG left, const std::vector<RowActionButton>& buttons) {
    return buttons.empty() ? card.right - 12 : std::max(left + 40, buttons.front().bounds.left - 8);
}

bool NeedsTextPreview(const ActivePageItemMetadata& item, bool searching, RECT row, bool hasActions) {
    if (item.textContent.empty()) return false;
    if (item.textContent.size() >= kDisplayTextLimit ||
        item.textContent != DisplayTextForItem(item, searching)) return true;

    ::InflateRect(&row, -kRowOuterPadding, -4);
    const auto left = row.left + kRowInnerPadding;
    const auto buttons = hasActions ? BuildRowActionButtons(row, item) : std::vector<RowActionButton>{};
    const auto dc = ::GetDC(nullptr);
    if (!dc) return true;
    const auto font = ::SelectObject(dc, ItemTitleFont());
    SIZE size{};
    const auto measured = ::GetTextExtentPoint32W(dc, item.textContent.data(),
        static_cast<int>(item.textContent.size()), &size);
    ::SelectObject(dc, font);
    ::ReleaseDC(nullptr, dc);
    return !measured || size.cx > RowTitleRight(row, left, buttons) - left;
}
}  // namespace

void MainWindow::SyncPreviewWindow() {
    if (previewWindow_ == nullptr) {
        return;
    }

    if (!imagePreviewEnabled_ || !state_.IsVisible()) {
        if (contentModel_) contentModel_->ClearTextPreview();
        previewWindow_->Hide();
        return;
    }

    if (pendingSearch_) {
        previewWindow_->Hide();
        return;
    }

    // A background page completion must not reload the off-screen selection:
    // that page is outside the viewport cache and would be evicted on every
    // completion, producing an endless fetch/repaint cycle while scrolling.
    if (contentModel_ != nullptr && contentModel_->IsAsync() && listControl_ != nullptr &&
        ::IsWindow(listControl_)) {
        const auto top = ListView_GetTopIndex(listControl_);
        const auto count = std::max(1, ListView_GetCountPerPage(listControl_));
        if (state_.SelectedIndex() < top || state_.SelectedIndex() > top + count) {
            contentModel_->ClearTextPreview();
            previewWindow_->Hide();
            return;
        }
    }

    const auto item = GetSelectedItemMetadata();
    if (item && item->kind == ItemKind::Text) {
        const auto anchor = BuildPreviewAnchorRect();
        const auto row = RectHasArea(anchor) ? anchor : ResolveClientRect();
        if (NeedsTextPreview(*item, !state_.Search().empty(), row, dataActionsEnabled_)) {
            auto body = contentModel_->PreviewTextFor(*item);
            if (!body) {
                if (!contentModel_->TextPreviewFailed()) {
                    previewWindow_->Hide();  // Never leave the previous selection visible while loading.
                    return;
                }
                body = std::make_shared<const std::wstring>(UiText(
                    L"Unable to load full text. Press F5 to retry.", L"无法加载全文，按 F5 重试。"));
            }
            const auto title = UiText(L"Text preview", L"文本预览");
            const auto& shown = previewWindow_->Content();
            if (previewWindow_->IsVisible() && shown.kind == PreviewContentKind::Text &&
                shown.title == title && (shown.textBody == body || shown.Body() == *body)) {
                previewWindow_->MoveText(anchor);
            } else {
                previewWindow_->ShowText(title, std::move(body), anchor);
            }
            return;
        }
    }
    if (contentModel_) contentModel_->ClearTextPreview();
    if (!item.has_value() || item->kind != ItemKind::Image) {
        previewWindow_->Hide();
        return;
    }

    const auto& previewPath = item->imageRelPath.empty() ? item->thumbRelPath : item->imageRelPath;
    if (previewPath.empty()) {
        previewWindow_->Hide();
        return;
    }

    if (previewWindow_->IsVisible() && previewWindow_->ImagePath() == previewPath) {
        previewWindow_->MoveImage(BuildPreviewAnchorRect(), 520, 420);
        return;
    }

    previewWindow_->ShowImage(previewPath, BuildPreviewAnchorRect(), 520, 420, item->thumbRelPath);
}

bool MainWindow::HandleListDataNotification(const LPARAM notificationParam) const {
    const auto* header = reinterpret_cast<const NMHDR*>(notificationParam);
    if (header == nullptr || header->hwndFrom != listControl_) {
        return false;
    }

    if (header->code == LVN_ODCACHEHINT) {
        if (deferringViewportPrefetch_) return true;
        if (contentModel_ != nullptr) {
            const auto* hint = reinterpret_cast<const NMLVCACHEHINT*>(notificationParam);
            if (hint != nullptr) {
                if (contentModel_->IsAsync() && listControl_ != nullptr && ::IsWindow(listControl_)) {
                    // Native hints may include selected/off-screen items. They
                    // must not replace the actual viewport used for eviction.
                    const auto top = std::max(0, ListView_GetTopIndex(listControl_));
                    const auto visibleCount = std::max(1, ListView_GetCountPerPage(listControl_));
                    contentModel_->PrimeVisibleRange(top, top + visibleCount);
                } else {
                    contentModel_->PrimeVisibleRange(hint->iFrom, hint->iTo);
                }
            }
        }
        return true;
    }

    if (header->code != LVN_GETDISPINFO) {
        return false;
    }

    auto* notification = reinterpret_cast<NMLVDISPINFOW*>(notificationParam);
    if (notification == nullptr || (notification->item.mask & LVIF_TEXT) == 0U) {
        return true;
    }

    if (notification->item.pszText != nullptr && notification->item.cchTextMax > 0) {
        const auto* row = ResolveCachedRowAt(notification->item.iItem);
        // Copy immediately: cache mutations can invalidate the borrowed row.
        wcsncpy_s(notification->item.pszText, notification->item.cchTextMax,
                  row != nullptr ? row->row.primaryText.c_str() : L"", _TRUNCATE);
    }

    return true;
}

std::optional<LRESULT> MainWindow::HandleCustomDrawNotification(const LPARAM lParam) const {
    const auto* header = reinterpret_cast<const NMHDR*>(lParam);
    if (header == nullptr || header->hwndFrom != listControl_ || header->code != NM_CUSTOMDRAW) {
        return std::nullopt;
    }

    auto* customDraw = reinterpret_cast<NMLVCUSTOMDRAW*>(lParam);
    switch (customDraw->nmcd.dwDrawStage) {
        case CDDS_PREPAINT:
            fullListRepaintPending_ = false;
            // WM_ERASEBKGND is suppressed: every paint must cover the invalid region,
            // including empty results and space below the last row.
            return static_cast<LRESULT>(
                DrawVisibleListRows(customDraw->nmcd.hdc) ? CDRF_SKIPDEFAULT : CDRF_NOTIFYITEMDRAW);
        case CDDS_ITEMPREPAINT:
            return static_cast<LRESULT>(DrawListRow(*customDraw) ? CDRF_SKIPDEFAULT : CDRF_DODEFAULT);
        case CDDS_ITEMPREPAINT | CDDS_SUBITEM:
            return static_cast<LRESULT>(CDRF_SKIPDEFAULT);
        default:
            return std::nullopt;
    }
}

void MainWindow::ScheduleFullListRepaint(const bool immediate) const {
    if (listControl_ == nullptr || ::IsWindow(listControl_) == FALSE) {
        return;
    }

    fullListRepaintPending_ = true;
    if (platformHooks_.repaintListControl) {
        platformHooks_.repaintListControl(listControl_);
        return;
    }
    auto flags = RDW_INVALIDATE | RDW_NOERASE;
    if (immediate) {
        flags |= RDW_UPDATENOW;
    }
    ::RedrawWindow(listControl_, nullptr, nullptr, flags);
}

bool MainWindow::DrawVisibleListRows(HDC deviceContext) const {
    if (deviceContext == nullptr || listControl_ == nullptr || ::IsWindow(listControl_) == FALSE) {
        return false;
    }

    RECT clientRect{};
    if (::GetClientRect(listControl_, &clientRect) == FALSE || !RectHasArea(clientRect)) {
        return false;
    }

    RECT dirty = clientRect;
    RECT clip{};
    const auto clipKind = ::GetClipBox(deviceContext, &clip);
    if (clipKind == NULLREGION) return true;
    if (clipKind != ERROR && !::IntersectRect(&dirty, &clientRect, &clip)) return true;

    // CDRF_SKIPDEFAULT bypasses native row rendering. Reuse one off-screen surface,
    // but only draw and copy the invalid area instead of rebuilding the whole list.
    // Keep the same DIB when the vertical scrollbar disappears during loading.
    RECT outer{};
    const auto bufferWidth = ::GetWindowRect(listControl_, &outer)
        ? std::max(clientRect.right, outer.right - outer.left) : clientRect.right;
    struct BufferedFrame {
        HDC target;
        HDC buffer;
        RECT dirty;
        ~BufferedFrame() {
            if (buffer != nullptr)
                ::BitBlt(target, dirty.left, dirty.top, dirty.right - dirty.left, dirty.bottom - dirty.top,
                         buffer, dirty.left, dirty.top, SRCCOPY);
        }
    } frame{deviceContext,
        listPaintBuffer_.Ensure(bufferWidth, clientRect.bottom) ? listPaintBuffer_.dc : nullptr, dirty};
    if (frame.buffer != nullptr) deviceContext = frame.buffer;
    auto savedDeviceContext = ::SaveDC(deviceContext);
    if (savedDeviceContext == 0 && frame.buffer != nullptr) {
        frame.buffer = nullptr;
        deviceContext = frame.target;
        savedDeviceContext = ::SaveDC(deviceContext);
    }
    ::IntersectClipRect(deviceContext, dirty.left, dirty.top, dirty.right, dirty.bottom);

    const auto backgroundBrush = ::CreateSolidBrush(kListSurface);
    const bool backgroundFilled = backgroundBrush && ::FillRect(deviceContext, &clientRect, backgroundBrush);
    ::DeleteObject(backgroundBrush);

    const auto rowCount = listView_.RowCount();
    if (rowCount <= 0) {
        const bool searching = !state_.Search().empty();
        const wchar_t* status = searching ? UiText(L"No results", L"没有匹配结果")
            : state_.ActiveTab() == PopupTab::Favorites ? UiText(L"Keep useful clips here", L"把常用内容收藏在这里")
            : UiText(L"Your clipboard, ready when you are", L"随时找回你复制的内容");
        if (contentModel_ != nullptr && contentModel_->IsLoading()) status = UiText(L"Loading...", L"正在加载…");
        else if (contentModel_ != nullptr && !contentModel_->LastError().empty()) status = UiText(L"Unable to load history", L"无法加载历史记录");
        RECT labelRect = clientRect;
        labelRect.top += 60;
        ::SetBkMode(deviceContext, TRANSPARENT);
        ::SetTextColor(deviceContext, kRowSecondaryText);
        const auto oldFont = ::SelectObject(deviceContext, BodyFont());
        ::DrawTextW(deviceContext, status, -1, &labelRect, DT_CENTER | DT_TOP | DT_SINGLELINE);
        if (contentModel_ == nullptr || (!contentModel_->IsLoading() && contentModel_->LastError().empty())) {
            RECT hintRect = labelRect;
            hintRect.top += 30; hintRect.left += 20; hintRect.right -= 20;
            ::SelectObject(deviceContext, ItemMetaFont());
            const auto* hint = searching ? UiText(L"Try another keyword or clear the search.", L"试试其他关键词，或清空搜索。")
                : state_.ActiveTab() == PopupTab::Favorites ? UiText(L"Select a history item and press Ctrl+D to save it.", L"选中历史记录，按 Ctrl+D 即可收藏。")
                : UiText(L"Copy text or an image to get started.", L"复制一段文字或一张图片，即可开始。");
            ::DrawTextW(deviceContext, hint, -1, &hintRect, DT_CENTER | DT_TOP | DT_WORDBREAK | DT_NOPREFIX);
        }
        ::SelectObject(deviceContext, oldFont);
        if (savedDeviceContext != 0) {
            ::RestoreDC(deviceContext, savedDeviceContext);
        }
        return true;
    }

    const auto topIndex = std::max(0, ListView_GetTopIndex(listControl_));
    if (contentModel_ != nullptr && contentModel_->IsAsync() && !deferringViewportPrefetch_) {
        // Full custom painting can bypass native LVN_ODCACHEHINT delivery.
        contentModel_->PrimeVisibleRange(topIndex,
            std::min(rowCount - 1, topIndex + std::max(1, ListView_GetCountPerPage(listControl_))));
    }
    const auto firstCandidate = std::max(0, topIndex - 3);
    const auto bottomLimit = dirty.bottom;
    for (int rowIndex = firstCandidate; rowIndex < rowCount; ++rowIndex) {
        auto rowRect = ResolveListRowRect(rowIndex);
        if (!RectHasArea(rowRect)) {
            continue;
        }
        if (rowRect.bottom <= dirty.top) {
            continue;
        }
        if (rowRect.top >= bottomLimit) {
            break;
        }

        DrawResolvedListRow(deviceContext, rowIndex, rowRect, rowIndex == state_.SelectedIndex(), backgroundFilled);
    }

    if (savedDeviceContext != 0) {
        ::RestoreDC(deviceContext, savedDeviceContext);
    }
    return true;
}

MainWindow::TitleCut* MainWindow::RetainedTitleCut(int index, const CachedResolvedRow& row) const {
    if (!contentModel_ || index < 0 || static_cast<size_t>(index) >= listPaintBuffer_.firstTitles.size() ||
        !row.item || row.item->tab != PopupTab::History || row.item->kind != ItemKind::Text || state_.Search().empty())
        return nullptr;
    const auto& page = contentModel_->HistoryPage();
    if (!page.listIdentity || page.request.offset != 0 || page.request.query != state_.Search() ||
        static_cast<size_t>(index) >= page.items.size() || page.items[index].id != row.item->historyId) return nullptr;
    // Keep only native cut points on this DIB. A new query or snapshot gets a
    // different identity even if the row IDs, order and title lengths match.
    if (listPaintBuffer_.titlePage != page.listIdentity) {
        listPaintBuffer_.titlePage = page.listIdentity;
        listPaintBuffer_.firstTitles = {};
    }
    return &listPaintBuffer_.firstTitles[index];
}

void MainWindow::CachedResolvedRow::DrawSingleLineTitle(HDC dc, RECT bounds, UINT flags, TitleCut* retained) const {
    const auto& text = row.primaryText;
    const int width = bounds.right - bounds.left;
    if (width <= 0 || text.size() < 96 || text.size() > kDisplayTextLimit || text.find(L'\0') != text.npos) {
        ::DrawTextW(dc, text.c_str(), -1, &bounds, flags);
        return;
    }

    // The row owns immutable text, and the list DIB always uses ItemTitleFont.
    // Cache only the native cut point, not another copy of the clipboard text.
    wchar_t label[kDisplayTextLimit + 5]; // DT_MODIFYSTRING can add four characters.
    if (retained && retained->width == width) titleCut = *retained;
    if (titleCut.width == width && titleCut.prefix >= 0 && static_cast<size_t>(titleCut.prefix + 3) < text.size()) {
        std::copy_n(text.data(), titleCut.prefix, label);
        std::copy_n(L"...", 4, label + titleCut.prefix);
        ::DrawTextW(dc, label, titleCut.prefix + 3, &bounds, flags & ~DT_END_ELLIPSIS);
        return;
    }
    std::copy(text.begin(), text.end(), label);
    std::fill_n(label + text.size(), 5, L'\0');
    if (!::DrawTextW(dc, label, -1, &bounds, flags | DT_MODIFYSTRING)) return;
    const auto length = static_cast<size_t>(std::find(label, label + text.size() + 5, L'\0') - label);
    if (length >= 3 && length < text.size() && std::equal(label + length - 3, label + length, L"...") &&
        std::equal(label, label + length - 3, text.begin())) {
        titleCut = {width, static_cast<int>(length - 3)};
        if (retained) *retained = titleCut;
    }
}

bool MainWindow::DrawResolvedListRow(
    HDC deviceContext,
    const int rowIndex,
    RECT rowRect,
    const bool selected, const bool backgroundFilled) const {
    const auto resolved = ResolveCachedRowAt(rowIndex);
    if (resolved == nullptr) {
        return false;
    }
    if (!RectHasArea(rowRect)) {
        rowRect = ResolveListRowRect(rowIndex);
    }
    if (!RectHasArea(rowRect)) {
        return false;
    }

    const auto savedDeviceContext = ::SaveDC(deviceContext);
    ::IntersectClipRect(deviceContext, rowRect.left, rowRect.top, rowRect.right, rowRect.bottom);

    const auto favoritesTextRow =
        resolved->item.has_value() && resolved->item->tab == PopupTab::Favorites && resolved->row.kind == ItemKind::Text;
    const auto showFavoriteDetails = favoritesTextRow && showListDetails_ && !resolved->row.secondaryText.empty();
    const auto previewImageSize = CurrentPreviewImageSize();

    if (!backgroundFilled) {
        const auto brush = ::CreateSolidBrush(kListSurface);
        ::FillRect(deviceContext, &rowRect, brush);
        ::DeleteObject(brush);
    }

    RECT cardRect = rowRect;
    ::InflateRect(&cardRect, -kRowOuterPadding, -4);
    FillRoundedRect(deviceContext, cardRect,
                    selected ? kRowSelectedSurface : kRowSurface,
                    selected ? kRowSelectedBorder : kRowBorder);

    std::vector<RowActionButton> rowActionButtons;
    if (dataActionsEnabled_ && resolved->item.has_value() && hoveredRowIndex_ == rowIndex) {
        rowActionButtons = BuildRowActionButtons(cardRect, *resolved->item);
    }

    auto contentLeft = cardRect.left + kRowInnerPadding;
    if (resolved->row.kind == ItemKind::Image) {
        RECT previewRect{
            cardRect.left + kRowInnerPadding,
            cardRect.top + kRowInnerPadding,
            cardRect.left + kRowInnerPadding + previewImageSize,
            cardRect.top + kRowInnerPadding + previewImageSize,
        };

        if (::RectVisible(deviceContext, &previewRect) && !DrawFallbackImageIntoRect(
                deviceContext,
                previewRect,
                resolved->row.thumbPath,
                resolved->row.imagePath,
                imageStoreRoot_, hwnd_, imageClientId_)) {
            DrawPreviewPlaceholder(deviceContext, previewRect, UiText(L"Preview", L"预览"));
        } else if (::RectVisible(deviceContext, &previewRect)) {
            const auto pen = ::CreatePen(PS_SOLID, 1, kPreviewTileBorder);
            const auto oldPen = static_cast<HPEN>(::SelectObject(deviceContext, pen));
            const auto oldBrush = static_cast<HBRUSH>(::SelectObject(deviceContext, ::GetStockObject(HOLLOW_BRUSH)));
            ::RoundRect(deviceContext, previewRect.left, previewRect.top, previewRect.right, previewRect.bottom, 12, 12);
            ::SelectObject(deviceContext, oldBrush);
            ::SelectObject(deviceContext, oldPen);
            ::DeleteObject(pen);
        }

        contentLeft = previewRect.right + 12;
    }

    RECT titleRect{
        contentLeft,
        cardRect.top + 7,
        RowTitleRight(cardRect, contentLeft, rowActionButtons),
        cardRect.top + 27,
    };
    UINT titleFlags = DT_LEFT | DT_TOP | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX;
    const bool timelineRow = contentModel_ && contentModel_->InHistoryContext();
    if (timelineRow) {
        titleRect.top = cardRect.top + 6;
        titleRect.bottom = cardRect.top + 27;
    }
    if (favoritesTextRow) {
        titleRect.top = cardRect.top + (compactListLayout_ ? 10 : 12);
        titleRect.bottom = showFavoriteDetails
            ? cardRect.top + (compactListLayout_ ? 30 : 50)
            : cardRect.bottom - (compactListLayout_ ? 10 : 12);
        titleFlags = compactListLayout_
            ? DT_LEFT | DT_TOP | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX
            : DT_LEFT | DT_TOP | DT_WORDBREAK | DT_WORD_ELLIPSIS | DT_NOPREFIX;
    }

    ::SetBkMode(deviceContext, TRANSPARENT);
    ::SetTextColor(deviceContext, kRowPrimaryText);
    auto oldFont = ::SelectObject(deviceContext, ItemTitleFont());
    if (::RectVisible(deviceContext, &titleRect)) {
        if (deviceContext == listPaintBuffer_.dc && oldFont && oldFont != HGDI_ERROR && (titleFlags & DT_SINGLELINE))
            resolved->DrawSingleLineTitle(deviceContext, titleRect, titleFlags, RetainedTitleCut(rowIndex, *resolved));
        else ::DrawTextW(deviceContext, resolved->row.primaryText.c_str(), -1, &titleRect, titleFlags);
    }

    RECT detailRect{
        contentLeft,
        titleRect.bottom + 3,
        cardRect.right - 12,
        cardRect.bottom - 6,
    };
    if (timelineRow) {
        detailRect.top = titleRect.bottom + 2;
        detailRect.right = cardRect.right - 12;
        detailRect.bottom = cardRect.bottom - 4;
    }
    if (favoritesTextRow) {
        detailRect.top = titleRect.bottom + (compactListLayout_ ? 3 : 6);
        detailRect.bottom = cardRect.bottom - (compactListLayout_ ? 8 : 12);
    }
    if (showListDetails_ && (!favoritesTextRow || showFavoriteDetails) && ::RectVisible(deviceContext, &detailRect)) {
        ::SetTextColor(deviceContext, kRowSecondaryText);
        ::SelectObject(deviceContext, ItemMetaFont());
        ::DrawTextW(deviceContext, resolved->row.secondaryText.c_str(), -1, &detailRect,
                    DT_LEFT | DT_TOP | DT_WORDBREAK | DT_END_ELLIPSIS | DT_NOPREFIX);
    }

    for (const auto& button : rowActionButtons) {
        DrawRowActionButton(
            deviceContext,
            button,
            hoveredRowActionId_ == RowActionId(button.action));
    }
    ::SelectObject(deviceContext, oldFont);
    if (savedDeviceContext != 0) {
        ::RestoreDC(deviceContext, savedDeviceContext);
    }
    return true;
}

bool MainWindow::DrawListRow(const NMLVCUSTOMDRAW& customDraw) const {
    RECT rowRect = customDraw.nmcd.rc;
    const auto rowIndex = static_cast<int>(customDraw.nmcd.dwItemSpec);
    return DrawResolvedListRow(customDraw.nmcd.hdc, rowIndex, rowRect, rowIndex == state_.SelectedIndex(), false);
}

HWND MainWindow::ReadForegroundWindow() const {
    if (platformHooks_.getForegroundWindow) {
        return platformHooks_.getForegroundWindow();
    }

    return ::GetForegroundWindow();
}

HWND MainWindow::ReadFocusWindow(const HWND targetWindow) const {
    if (targetWindow == nullptr || ::IsWindow(targetWindow) == FALSE) {
        return nullptr;
    }

    const auto threadId = ::GetWindowThreadProcessId(targetWindow, nullptr);
    if (threadId == 0) {
        return nullptr;
    }

    GUITHREADINFO info{};
    info.cbSize = sizeof(info);
    if (::GetGUIThreadInfo(threadId, &info) == FALSE) {
        return nullptr;
    }

    return info.hwndFocus;
}

void MainWindow::CapturePasteTargetWindow() {
    const auto foregroundWindow = ReadForegroundWindow();
    if (foregroundWindow != nullptr && foregroundWindow != hwnd_) {
        lastPasteTargetWindow_ = foregroundWindow;
        lastPasteTargetFocusWindow_ = ReadFocusWindow(foregroundWindow);
    }
}

void MainWindow::RestorePasteTargetWindow(const HWND targetWindow) const {
    if (targetWindow == nullptr) {
        return;
    }

    if (platformHooks_.setForegroundWindow) {
        platformHooks_.setForegroundWindow(targetWindow);
    } else if (::IsWindow(targetWindow) != FALSE) {
        ::SetForegroundWindow(targetWindow);
    }

    const auto focusWindow =
        (lastPasteTargetFocusWindow_ != nullptr && ::IsWindow(lastPasteTargetFocusWindow_) != FALSE)
            ? lastPasteTargetFocusWindow_
            : targetWindow;
    const auto focusThreadId =
        (focusWindow != nullptr && ::IsWindow(focusWindow) != FALSE)
            ? ::GetWindowThreadProcessId(focusWindow, nullptr)
            : 0;
    const auto currentThreadId = ::GetCurrentThreadId();
    const bool attachedInputQueues =
        focusThreadId != 0 && focusThreadId != currentThreadId &&
        ::AttachThreadInput(currentThreadId, focusThreadId, TRUE) != FALSE;

    if (platformHooks_.setActiveWindow) {
        platformHooks_.setActiveWindow(targetWindow);
    } else if (::IsWindow(targetWindow) != FALSE) {
        ::SetActiveWindow(targetWindow);
    }

    if (focusWindow != nullptr && ::IsWindow(focusWindow) != FALSE) {
        ::SetFocus(focusWindow);
    }

    if (attachedInputQueues) {
        ::AttachThreadInput(currentThreadId, focusThreadId, FALSE);
    }
}

void MainWindow::EmitShowRequest(const bool revealWindow) {
    const MainWindowShowRequest request{
        true,
        state_.FocusTarget(),
        state_.ActiveTab(),
        state_.Search(),
        state_.SelectedIndex(),
    };

    platformState_.lastShowRequest = request;
    ++platformState_.showRequestCount;
    if (revealWindow) {
        CapturePasteTargetWindow();
        if (platformHooks_.showWindow) {
            platformHooks_.showWindow(hwnd_, request);
        } else {
            const auto visibilityRequest = BuildVisibilityRequest(request);
            if (platformHooks_.applyVisibilityRequest) {
                platformHooks_.applyVisibilityRequest(visibilityRequest);
            } else {
                ApplyVisibilityRequest(visibilityRequest);
            }
        }

        if (request.activate && hwnd_ != nullptr && ::IsWindow(hwnd_) != FALSE) {
            ::SetForegroundWindow(hwnd_);
        }
        HideListHeaderWindow(listControl_);
    }
    ApplyFocusTarget();

    if (callbacks_.onShow) {
        callbacks_.onShow(request);
    }
}

void MainWindow::ApplyFocusTarget() {
    if (hwnd_ == nullptr || ::IsWindow(hwnd_) == FALSE || state_.IsVisible() == false) {
        return;
    }

    HWND target = nullptr;
    switch (state_.FocusTarget()) {
        case PopupFocusTarget::Search:
            target = searchEdit_;
            break;
        case PopupFocusTarget::List:
            target = listControl_;
            break;
        case PopupFocusTarget::None:
        default:
            target = hwnd_;
            break;
    }

    if (target != nullptr && ::IsWindow(target) != FALSE) {
        ::SetFocus(target);
    }
}

std::optional<MainWindowTabKeyAction> MainWindow::ResolveTabKeyAction(const bool shiftPressed) const {
    if (!callbacks_.resolveTabKeyAction) {
        return std::nullopt;
    }

    return callbacks_.resolveTabKeyAction(MainWindowTabKeyRequest{
        state_.ActiveTab(),
        state_.FocusTarget(),
        shiftPressed,
    });
}

bool MainWindow::ApplyTabKeyAction(const MainWindowTabKeyAction action) {
    switch (action) {
        case MainWindowTabKeyAction::Ignore:
            return false;
        case MainWindowTabKeyAction::SwitchToPreviousTab:
            SwitchTab(StepPopupTab(state_.ActiveTab(), true));
            return true;
        case MainWindowTabKeyAction::SwitchToNextTab:
            SwitchTab(StepPopupTab(state_.ActiveTab()));
            return true;
        case MainWindowTabKeyAction::FocusSearch:
            FocusSearch();
            return true;
        default:
            return false;
    }
}

}  // namespace winclipboardx
