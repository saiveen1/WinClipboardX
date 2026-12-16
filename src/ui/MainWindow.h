#pragma once

#include <array>
#include <memory>
#include <functional>
#include <deque>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include <windows.h>
#include <commctrl.h>

#include "core/PopupState.h"
#include "ui/MainWindowContentModel.h"
#include "ui/ListViewAdapter.h"
#include "ui/AsyncImageCache.h"

namespace winclipboardx {

class FavoriteEditDialog;
struct FavoriteEditDialogIntent;
struct FavoriteEditDialogState;
class PreviewWindow;

struct PendingPasteExecution {
    ActivePageItemMetadata item{};
    bool moveToTop = true;
    long long now = 0;
    bool restorePopupOnFailure = false;
    bool restorePopupAfterSuccess = false;
};

struct MainWindowShowRequest {
    bool activate = false;
    PopupFocusTarget focusTarget = PopupFocusTarget::None;
    PopupTab activeTab = PopupTab::History;
    std::wstring search;
    int selectedIndex = 0;
};

struct MainWindowClassRequest {
    HINSTANCE instance = nullptr;
    std::wstring className = L"WinClipboardX.MainWindow";
    WNDPROC windowProcedure = nullptr;
    UINT style = CS_HREDRAW | CS_VREDRAW;
};

struct MainWindowCreateRequest {
    HINSTANCE instance = nullptr;
    std::wstring className = L"WinClipboardX.MainWindow";
    std::wstring windowTitle = L"WinClipboardX";
    DWORD style = WS_POPUP | WS_CLIPCHILDREN | WS_CLIPSIBLINGS;
    DWORD exStyle = WS_EX_TOOLWINDOW | WS_EX_TOPMOST;
    int x = CW_USEDEFAULT;
    int y = CW_USEDEFAULT;
    int width = 468;
    int height = 560;
};

struct MainWindowChildControlRequest {
    HINSTANCE instance = nullptr;
    HWND parent = nullptr;
    std::wstring className;
    std::wstring windowText;
    DWORD style = 0;
    DWORD exStyle = 0;
    int x = 0;
    int y = 0;
    int width = 0;
    int height = 0;
    int controlId = 0;
};

struct MainWindowVisibilityRequest {
    HWND window = nullptr;
    HWND insertAfter = nullptr;
    int x = 0;
    int y = 0;
    int width = 0;
    int height = 0;
    UINT setWindowPosFlags = 0;
};

struct MainWindowPlatformState {
    std::optional<MainWindowClassRequest> lastClassRequest;
    std::optional<MainWindowCreateRequest> lastCreateRequest;
    std::optional<MainWindowChildControlRequest> lastSearchControlRequest;
    std::optional<MainWindowChildControlRequest> lastListControlRequest;
    std::optional<MainWindowShowRequest> lastShowRequest;
    int showRequestCount = 0;
    int hideRequestCount = 0;
};

struct MainWindowTextControlUpdate {
    HWND control = nullptr;
    std::wstring text;
};

struct MainWindowListControlUpdate {
    HWND control = nullptr;
    ListViewContentSnapshot content{};
    bool preserveScrollPosition = false;
};

struct MainWindowInvalidateRequest {
    HWND control = nullptr;
    std::optional<RECT> bounds;
    bool eraseBackground = false;
};

struct MainWindowPopupMenuItem {
    UINT id = 0;
    std::wstring label;
    bool checked = false;
    bool enabled = true;
};

struct MainWindowPopupMenuRequest {
    HWND owner = nullptr;
    POINT anchor{};
    std::vector<MainWindowPopupMenuItem> items;
};

struct MainWindowKeyModifiers {
    bool shiftPressed = false;
    bool controlPressed = false;
};

enum class MainWindowTabKeyAction {
    Ignore,
    SwitchToPreviousTab,
    SwitchToNextTab,
    FocusSearch,
};

struct MainWindowTabKeyRequest {
    PopupTab activeTab = PopupTab::History;
    PopupFocusTarget focusTarget = PopupFocusTarget::None;
    bool shiftPressed = false;
};

struct MainWindowCallbacks {
    std::function<void(const MainWindowShowRequest&)> onShow;
    std::function<void()> onHide;
    std::function<bool(const FavoriteEditDialogIntent&, FavoriteEditDialogState&)>
        presentFavoriteEditDialog;
    std::function<std::optional<MainWindowTabKeyAction>(const MainWindowTabKeyRequest&)>
        resolveTabKeyAction;
};

struct MainWindowPlatformHooks {
    std::function<ATOM(const MainWindowClassRequest&)> registerWindowClass;
    std::function<HWND(const MainWindowCreateRequest&)> createWindowFromRequest;
    std::function<HWND(HINSTANCE)> createWindow;
    std::function<HWND(const MainWindowChildControlRequest&)> createChildControl;
    std::function<bool(const MainWindowVisibilityRequest&)> applyVisibilityRequest;
    std::function<void(const MainWindowTextControlUpdate&)> setControlText;
    std::function<void(const MainWindowListControlUpdate&)> syncListContent;
    std::function<void(const MainWindowInvalidateRequest&)> invalidateControl;
    std::function<void(HWND)> repaintListControl;
    std::function<std::optional<UINT>(const MainWindowPopupMenuRequest&)> showPopupMenu;
    std::function<std::wstring(HWND)> readControlText;
    std::function<int(HWND)> readListSelection;
    std::function<std::optional<POINT>()> readCursorPosition;
    std::function<std::optional<RECT>(POINT)> resolveWorkAreaForPoint;
    std::function<RECT(HWND)> resolveWorkArea;
    std::function<HWND()> getForegroundWindow;
    std::function<bool(HWND)> setForegroundWindow;
    std::function<HWND(HWND)> setActiveWindow;
    std::function<void(HWND, const MainWindowShowRequest&)> showWindow;
    std::function<void(HWND)> hideWindow;
    std::function<void(const std::wstring&)> onSearchDispatch;
    // Optional deterministic clock for both edit spacing and elapsed-time checks.
    std::function<ULONGLONG()> searchTickMillis;
    std::function<void(const std::wstring&, UINT)> onSearchScheduled;
    std::function<void(const std::wstring&)> onSearchApplying;
};

enum class MainWindowCommand {
    ToggleVisibility,
    ShowHistory,
    ShowImages,
    ShowFavorites,
    FocusSearch,
    Hide,
};

class MainWindow {
public:
    static constexpr UINT kContentReadyMessage = WM_APP + 0x361;
    static constexpr UINT_PTR kSearchDebounceTimer = 0x5743;
    explicit MainWindow(MainWindowCallbacks callbacks = {},
                        MainWindowPlatformHooks platformHooks = {});
    ~MainWindow();

    bool Create(HINSTANCE instance);
    bool IsCreated() const noexcept;

    bool RouteCommand(MainWindowCommand command);
    bool RouteKeyDown(UINT virtualKey, MainWindowKeyModifiers modifiers, long long now = 0);
    bool RouteKeyDown(UINT virtualKey, MainWindowKeyModifiers modifiers, long long now,
                      bool moveToTop);
    bool RouteKeyDown(UINT virtualKey, bool shiftPressed = false, long long now = 0);
    bool RouteKeyDown(UINT virtualKey, bool shiftPressed, long long now, bool moveToTop);
    bool RouteCharacterInput(wchar_t character);

    void ShowPopup();
    void TogglePopup();
    void OpenPopupFresh();
    void HidePopup();
    void FocusSearch();
    void SwitchTab(PopupTab tab);
    void SetSearch(std::wstring value, bool syncSearchControl = true);
    bool ShowSelectedHistoryContext(HistorySortMode sortMode = HistorySortMode::FirstCaptured);
    bool ShowHistoryContextMenu();
    bool ReturnFromHistoryContext();
    void SetSelectedIndex(int index, bool preserveScrollPosition = false);
    void SetRowCount(int rowCount);
    void SetImagePreviewEnabled(bool enabled);
    void SetImageStoreRoot(std::wstring root);
    void SetAutoHideOnFocusLoss(bool enabled);
    void SetAutoFocusSearch(bool enabled);
    void SetHideAfterPaste(bool enabled);
    void SetPasteToTop(bool enabled);
    void SetListPresentation(bool compactLayout, bool showDetails);
    void SetWindowMetrics(int width, int height, std::wstring anchorMode);
    void LayoutChildControls();
    void RefreshLanguage();
    bool AutoHideOnFocusLossEnabled() const noexcept;
    bool ExecuteSelectedItem(bool moveToTop, long long now);
    bool ExecuteSelectedHistoryItem(bool moveToTop, long long now);
    std::optional<FavoriteItem> EditSelectedFavorite(FavoriteEditDialog& dialog);
    std::optional<FavoriteToggleResult> ToggleFavoriteOnSelectedHistoryItem(long long now);
    std::optional<HistoryItem> TogglePinnedOnSelectedHistoryItem(long long now);
    bool DeleteSelectedHistoryItem();
    bool DeleteSelectedFavorite();
    std::optional<ActivePageItemMetadata> GetSelectedItemMetadata() const;
    void AttachContentModel(MainWindowContentModel* contentModel);
    void AttachPreviewWindow(PreviewWindow* previewWindow);
    bool RouteControlNotification(HWND control, UINT notificationCode, long long now = 0,
                                  LPARAM notificationParam = 0);
    bool RouteControlNotification(HWND control, UINT notificationCode, long long now, bool moveToTop,
                                  LPARAM notificationParam = 0);
    bool RoutePointerUp(POINT point, long long now = 0);

    HWND Handle() const noexcept;
    const PopupState& State() const noexcept;
    const ListViewAdapter& ListAdapter() const noexcept;
    const MainWindowPlatformState& PlatformState() const noexcept;
    MainWindowContentModel* ContentModel() const noexcept;
    void SyncPreviewWindow();
    void ExecutePendingPaste();
    void ApplyPendingSearch();
    void DispatchScheduledSearch(bool timer);
    void OnAsyncImageReady(ULONG_PTR client);
    void OnNativeWindowDestroyed();
    void SetActivityText(std::wstring text);
    const std::wstring& ActivityText() const noexcept;
    void SetDataActionsEnabled(bool enabled);
    void HandleListPointerMove(POINT point);
    void HandleListPointerLeave();
    void ScheduleFullListRepaint(bool immediate = false) const;
    bool HandleListDataNotification(LPARAM notificationParam) const;
    std::optional<LRESULT> HandleCustomDrawNotification(LPARAM lParam) const;

private:
    struct TitleCut {
        int width = 0, prefix = -1;
    };

    struct ListPaintBuffer {
        HDC dc = nullptr;
        HBITMAP bitmap = nullptr;
        HGDIOBJ previousBitmap = nullptr;
        SIZE size{};
        std::shared_ptr<const HistoryListIdentity> titlePage;
        std::array<TitleCut, 16> firstTitles{};
        ListPaintBuffer() = default;
        ~ListPaintBuffer();
        ListPaintBuffer(const ListPaintBuffer&) = delete;
        ListPaintBuffer& operator=(const ListPaintBuffer&) = delete;
        bool Ensure(int width, int height);
        void Reset();
    };

    struct CachedResolvedRow {
        ListViewRow row{};
        std::optional<ActivePageItemMetadata> item{};
        mutable TitleCut titleCut;
        void DrawSingleLineTitle(HDC dc, RECT bounds, UINT flags, TitleCut* retained) const;
    };

    TitleCut* RetainedTitleCut(int index, const CachedResolvedRow& row) const;

    bool SearchEditHasFocus() const;
    struct SearchWake;
    void CancelSearchTimer();
    void ScheduleSearch(std::wstring text);
    bool BeginDataAction();
    void SelectAllSearchText() const;
    MainWindowClassRequest BuildClassRequest(HINSTANCE instance) const;
    MainWindowCreateRequest BuildCreateRequest(HINSTANCE instance) const;
    MainWindowChildControlRequest BuildSearchControlRequest() const;
    MainWindowChildControlRequest BuildListControlRequest() const;
    MainWindowVisibilityRequest BuildVisibilityRequest(const MainWindowShowRequest& request) const;
    MainWindowVisibilityRequest BuildHideRequest() const;
    std::vector<ListViewRow> BuildActiveRows() const;
    void ClearResolvedRowCache() const;
    bool CanResumeHistoryList() const;
    void PruneResolvedHistoryRows(int firstChanged = 0, int lastChanged = -1) const;
    const CachedResolvedRow* ResolveCachedRowAt(int index) const;
    RECT BuildPreviewAnchorRect() const;
    std::optional<POINT> ResolveAnchorPoint() const;
    RECT ResolveClientRect() const;
    RECT ResolveAnchorWorkArea(const std::optional<POINT>& anchorPoint) const;
    void HandleContentModelRefreshed();
    void SyncHistoryContextView();
    void EnsureListImageList();
    int CurrentRowMetricHeight() const noexcept;
    int CurrentPreviewImageSize() const noexcept;
    void EnsureChildControls();
    void RefreshContentModel();
    void SyncListViewFromContentModel();
    void SyncSearchControl();
    void SyncListControl(bool preserveScrollPosition = false);
    void SyncSelectionOnlyFromState(int previousSelectedIndex, bool preserveScrollPosition);
    bool TrySyncListControlSelectionOnly(int previousSelectedIndex, bool preserveScrollPosition);
    void SyncSelectionFromState(bool preserveScrollPosition = false);
    RECT ResolveListRowRect(int index) const;
    RECT ResolveListHoverInvalidationRect(int index) const;
    std::optional<RECT> ResolveListInvalidationBounds(int firstIndex, int secondIndex) const;
    void InvalidateListControl(std::optional<RECT> bounds = std::nullopt) const;
    int ResolveActiveHistoryIndex(long long historyId) const;
    std::optional<UINT> ShowPopupMenu(const RECT& bounds,
                                      const std::vector<MainWindowPopupMenuItem>& items) const;
    bool TryHandleListRowActionClick(const NMITEMACTIVATE& notification, long long now);
    bool ExecuteActiveItem(const ActivePageItemMetadata& item, bool moveToTop, long long now);
    bool DrawVisibleListRows(HDC deviceContext) const;
    bool DrawResolvedListRow(HDC deviceContext, int rowIndex, RECT rowRect, bool selected, bool backgroundFilled) const;
    bool DrawListRow(const NMLVCUSTOMDRAW& customDraw) const;
    HWND ReadForegroundWindow() const;
    HWND ReadFocusWindow(HWND targetWindow) const;
    void CapturePasteTargetWindow();
    void RestorePasteTargetWindow(HWND targetWindow) const;
    void EmitShowRequest(bool revealWindow = true);
    void ApplyFocusTarget();
    std::optional<MainWindowTabKeyAction> ResolveTabKeyAction(bool shiftPressed) const;
    bool ApplyTabKeyAction(MainWindowTabKeyAction action);

    HINSTANCE instance_ = nullptr;
    HWND hwnd_ = nullptr;
    HWND searchEdit_ = nullptr;
    HWND listControl_ = nullptr;
    bool created_ = false;
    bool ownsWindow_ = false;
    MainWindowCallbacks callbacks_;
    MainWindowPlatformHooks platformHooks_;
    MainWindowPlatformState platformState_{};
    PopupState state_{};
    ListViewAdapter listView_{};
    MainWindowContentModel* contentModel_ = nullptr;
    PreviewWindow* previewWindow_ = nullptr;
    HIMAGELIST listRowImageList_ = nullptr;
    bool imagePreviewEnabled_ = true;
    std::wstring imageStoreRoot_{};
    bool autoHideOnFocusLoss_ = true;
    bool autoFocusSearch_ = false;
    bool hideAfterPaste_ = true;
    bool pasteToTop_ = true;
    bool compactListLayout_ = false;
    bool showListDetails_ = true;
    int windowWidth_ = 420;
    int windowHeight_ = 640;
    std::wstring windowAnchorMode_ = L"bottom_right";
    bool syncingSearchControl_ = false;
    std::unique_ptr<SearchWake> searchWake_;
    std::optional<std::wstring> pendingSearch_;
    ULONGLONG lastSearchEditTick_ = 0;
    ULONGLONG searchTimerStart_ = 0;
    UINT searchDelayMillis_ = 0;
    ULONG_PTR imageClientId_ = AsyncImageCache::NewClientId();
    std::wstring activityText_;
    bool dataActionsEnabled_ = true;
    bool syncingListControl_ = false;
    bool refreshingContentModel_ = false;
    bool deferringViewportPrefetch_ = false;
    HWND lastPasteTargetWindow_ = nullptr;
    HWND lastPasteTargetFocusWindow_ = nullptr;
    int hoveredRowIndex_ = -1;
    int hoveredRowActionId_ = 0;
    bool listTrackingMouseLeave_ = false;
    std::optional<PendingPasteExecution> pendingPasteExecution_{};
    mutable bool fullListRepaintPending_ = false;
    mutable ListPaintBuffer listPaintBuffer_;
    mutable std::unordered_map<int, CachedResolvedRow> resolvedRowCache_{};
    mutable std::deque<int> resolvedRowCacheOrder_{};
    static constexpr size_t kResolvedRowCacheLimit = 512;
};

}  // namespace winclipboardx
