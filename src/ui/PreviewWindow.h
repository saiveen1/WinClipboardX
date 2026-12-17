#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <windows.h>

#include "storage/ThumbnailWorker.h"
#include "ui/AsyncImageCache.h"

namespace winclipboardx {

enum class PreviewContentKind {
    None,
    Image,
    Text,
};

struct PreviewContent {
    PreviewContentKind kind = PreviewContentKind::None;
    std::wstring title;
    std::shared_ptr<const std::wstring> textBody;
    std::wstring imagePath;
    PreviewMetrics metrics{};

    std::wstring_view Body() const noexcept { return textBody ? std::wstring_view(*textBody) : std::wstring_view{}; }
};

struct PreviewWindowShowRequest : PreviewContent {
    bool activate = false;
    int x = CW_USEDEFAULT;
    int y = CW_USEDEFAULT;
};

struct PreviewWindowClassRequest {
    HINSTANCE instance = nullptr;
    std::wstring className = L"WinClipboardX.PreviewWindow";
    WNDPROC windowProcedure = nullptr;
    UINT style = CS_HREDRAW | CS_VREDRAW;
};

struct PreviewWindowCreateRequest {
    HINSTANCE instance = nullptr;
    std::wstring className = L"WinClipboardX.PreviewWindow";
    std::wstring windowTitle = L"WinClipboardX Preview";
    DWORD style = WS_POPUP | WS_CLIPCHILDREN | WS_CLIPSIBLINGS;
    DWORD exStyle = WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE;
    int x = CW_USEDEFAULT;
    int y = CW_USEDEFAULT;
    int width = 1;
    int height = 1;
    void* userData = nullptr;
};

struct PreviewWindowVisibilityRequest {
    HWND window = nullptr;
    int showCommand = SW_HIDE;
    HWND insertAfter = nullptr;
    int x = 0;
    int y = 0;
    int width = 0;
    int height = 0;
    UINT setWindowPosFlags = 0;
};

struct PreviewWindowPlatformState {
    std::optional<PreviewWindowClassRequest> lastClassRequest;
    std::optional<PreviewWindowCreateRequest> lastCreateRequest;
    std::shared_ptr<const PreviewWindowShowRequest> lastShowRequest;
    std::optional<PreviewWindowVisibilityRequest> lastVisibilityRequest;
    int showRequestCount = 0;
    int hideRequestCount = 0;
};

struct PreviewWindowCallbacks {
    std::function<void(const PreviewWindowShowRequest&)> onShow;
    std::function<void()> onHide;
};

struct PreviewWindowPlatformHooks {
    std::function<ATOM(const PreviewWindowClassRequest&)> registerWindowClass;
    std::function<HWND(const PreviewWindowCreateRequest&)> createWindowFromRequest;
    std::function<HWND(HINSTANCE)> createWindow;
    std::function<bool(const PreviewWindowVisibilityRequest&)> applyVisibilityRequest;
    std::function<void(HWND)> updateWindow;
};

class PreviewWindow {
public:
    explicit PreviewWindow(PreviewWindowCallbacks callbacks = {},
                           PreviewWindowPlatformHooks platformHooks = {});
    ~PreviewWindow();

    bool Create(HINSTANCE instance);
    bool IsCreated() const noexcept;
    bool IsVisible() const noexcept;
    void SetImageStoreRoot(std::wstring root);
    const std::wstring& ImageStoreRoot() const noexcept;

    void ShowText(std::wstring title, std::wstring body, std::optional<RECT> anchor = std::nullopt);
    void ShowText(std::wstring title, std::shared_ptr<const std::wstring> body, std::optional<RECT> anchor);
    void MoveText(const RECT& anchorRect);
    void ShowImage(std::wstring imagePath);
    void ShowImage(std::wstring imagePath, int sourceWidth, int sourceHeight, int maxWidth, int maxHeight);
    void ShowImage(std::wstring imagePath, const RECT& anchorRect, int maxWidth, int maxHeight,
                   std::wstring fallbackPath = {});
    void MoveImage(const RECT& anchorRect, int maxWidth, int maxHeight);
    void Hide();

    HWND Handle() const noexcept;
    const PreviewContent& Content() const noexcept;
    const std::wstring& ImagePath() const noexcept;
    PreviewMetrics Metrics() const noexcept;
    const PreviewWindowPlatformState& PlatformState() const noexcept;
    std::shared_ptr<const DecodedImage> RequestImage() const;
    void OnAsyncImageReady(ULONG_PTR client);
    void OnNativeWindowDestroyed();
    void OnPageCommand(HWND control);
    bool OnHiddenTextTimer(UINT_PTR id);

private:
    PreviewWindowClassRequest BuildClassRequest(HINSTANCE instance) const;
    PreviewWindowCreateRequest BuildCreateRequest(HINSTANCE instance) const;
    PreviewWindowVisibilityRequest BuildVisibilityRequest(
        const PreviewWindowShowRequest& request) const;
    PreviewWindowVisibilityRequest BuildHideRequest() const;
    void ApplyShow(const std::shared_ptr<const PreviewWindowShowRequest>& request, const wchar_t* caption);
    void ShowTextPage(bool mayKeepFirstPage = false);
    void CancelHiddenTextTimer();
    void ReleaseText();
    void CancelImageRequest();

    HINSTANCE instance_ = nullptr;
    HWND hwnd_ = nullptr;
    HWND textControl_ = nullptr;
    HWND previousPageControl_ = nullptr;
    HWND nextPageControl_ = nullptr;
    std::vector<size_t> pageStarts_;
    size_t pageEnd_ = 0;
    UINT_PTR hiddenTextTimer_ = 0;
    bool created_ = false;
    bool ownsWindow_ = false;
    bool visible_ = false;
    std::shared_ptr<const PreviewContent> content_;
    std::wstring imageStoreRoot_{};
    std::wstring fallbackImagePath_{};
    std::optional<RECT> anchorRect_;
    int imageMaxWidth_ = 320;
    int imageMaxHeight_ = 240;
    ULONG_PTR imageClientId_ = AsyncImageCache::NewClientId();
    PreviewWindowCallbacks callbacks_;
    PreviewWindowPlatformHooks platformHooks_;
    PreviewWindowPlatformState platformState_{};
};

}  // namespace winclipboardx
