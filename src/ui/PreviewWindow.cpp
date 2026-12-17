#include "ui/PreviewWindow.h"
#include "ui/UiLanguage.h"


#include <algorithm>
#include <filesystem>
#include <utility>

namespace winclipboardx {
namespace {

constexpr int kDefaultPreviewWidth = 320;
constexpr int kDefaultPreviewHeight = 240;
constexpr int kPreviewPadding = 14;
constexpr int kPreviewGap = 12;
constexpr size_t kTextPageSize = 4096;
constexpr UINT kHiddenTextGraceMs = 3000;
constexpr size_t kReleaseTextUnits = 128u * 1024 / sizeof(wchar_t);
constexpr COLORREF kPreviewSurface = RGB(244, 247, 251);
constexpr COLORREF kPreviewBorder = RGB(212, 220, 231);
constexpr COLORREF kPreviewFallbackText = RGB(95, 108, 127);

PreviewWindow* PreviewWindowFromHandle(HWND hwnd) {
    return reinterpret_cast<PreviewWindow*>(::GetWindowLongPtrW(hwnd, GWLP_USERDATA));
}

HFONT PreviewFont() {
    static const HFONT font = ::CreateFontW(-15, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
        CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
    return font;
}

void DrawPreviewText(HDC deviceContext, RECT rect, const PreviewContent& content) {
    ::SetBkMode(deviceContext, TRANSPARENT);
    const auto brush = ::CreateSolidBrush(kPreviewSurface);
    ::FillRect(deviceContext, &rect, brush);
    ::DeleteObject(brush);

    RECT titleRect = rect;
    titleRect.left += kPreviewPadding;
    titleRect.top += kPreviewPadding;
    titleRect.right -= kPreviewPadding;
    titleRect.bottom = titleRect.top + 28;
    ::DrawTextW(deviceContext, content.title.c_str(), -1, &titleRect, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
}

RECT FitImageRect(const RECT& bounds, const int sourceWidth, const int sourceHeight) {
    RECT imageRect = bounds;
    if (sourceWidth <= 0 || sourceHeight <= 0) {
        return imageRect;
    }

    const auto targetWidth = imageRect.right - imageRect.left;
    const auto targetHeight = imageRect.bottom - imageRect.top;
    const auto widthScale = static_cast<double>(targetWidth) / static_cast<double>(sourceWidth);
    const auto heightScale = static_cast<double>(targetHeight) / static_cast<double>(sourceHeight);
    const auto scale = std::min(widthScale, heightScale);
    const auto drawWidth = std::max(1, static_cast<int>(static_cast<double>(sourceWidth) * scale));
    const auto drawHeight = std::max(1, static_cast<int>(static_cast<double>(sourceHeight) * scale));
    const auto originX = imageRect.left + ((targetWidth - drawWidth) / 2);
    const auto originY = imageRect.top + ((targetHeight - drawHeight) / 2);
    return RECT{originX, originY, originX + drawWidth, originY + drawHeight};
}

bool SameMetrics(const PreviewMetrics& left, const PreviewMetrics& right) {
    return left.width == right.width && left.height == right.height;
}

POINT ResolvePreviewPosition(const RECT& anchorRect, const PreviewMetrics& metrics) {
    RECT workArea{};
    MONITORINFO monitorInfo{};
    monitorInfo.cbSize = sizeof(monitorInfo);
    if (::GetMonitorInfoW(::MonitorFromRect(&anchorRect, MONITOR_DEFAULTTONEAREST), &monitorInfo) != FALSE) {
        workArea = monitorInfo.rcWork;
    } else {
        workArea = RECT{0, 0, 1920, 1080};
    }

    auto x = anchorRect.right + kPreviewGap;
    auto y = anchorRect.top;
    if (x + metrics.width > workArea.right) {
        x = anchorRect.left - metrics.width - kPreviewGap;
    }
    if (x < workArea.left) {
        x = std::max(workArea.left, workArea.right - metrics.width);
    }

    if (y + metrics.height > workArea.bottom) {
        y = workArea.bottom - metrics.height;
    }
    if (y < workArea.top) {
        y = workArea.top;
    }

    return POINT{x, y};
}

void DrawPreviewImage(HDC deviceContext, RECT rect, const std::shared_ptr<const DecodedImage>& image) {
    ::SetBkMode(deviceContext, TRANSPARENT);
    const auto brush = ::CreateSolidBrush(kPreviewSurface);
    ::FillRect(deviceContext, &rect, brush);
    ::DeleteObject(brush);

    const auto borderPen = ::CreatePen(PS_SOLID, 1, kPreviewBorder);
    const auto oldPen = static_cast<HPEN>(::SelectObject(deviceContext, borderPen));
    const auto oldBrush = static_cast<HBRUSH>(::SelectObject(deviceContext, ::GetStockObject(HOLLOW_BRUSH)));
    ::Rectangle(deviceContext, rect.left, rect.top, rect.right, rect.bottom);
    ::SelectObject(deviceContext, oldBrush);
    ::SelectObject(deviceContext, oldPen);
    ::DeleteObject(borderPen);

    RECT imageRect = rect;
    imageRect.left += kPreviewPadding;
    imageRect.top += kPreviewPadding;
    imageRect.right -= kPreviewPadding;
    imageRect.bottom -= kPreviewPadding;

    if (!image) {
        ::SetTextColor(deviceContext, kPreviewFallbackText);
        ::DrawTextW(deviceContext, UiText(L"Image preview", L"图片预览"), -1, &imageRect,
                    DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
        return;
    }
    image->Draw(deviceContext, FitImageRect(imageRect, image->width, image->height));
}

LRESULT CALLBACK PreviewWindowProcedure(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    if (message == WM_NCCREATE) {
        const auto* create = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        ::SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(create->lpCreateParams));
        return TRUE;
    }

    auto* window = PreviewWindowFromHandle(hwnd);
    if (window == nullptr) {
        return DefWindowProcW(hwnd, message, wParam, lParam);
    }

    switch (message) {
        case WM_NCDESTROY:
            window->OnNativeWindowDestroyed();
            ::SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
            return DefWindowProcW(hwnd, message, wParam, lParam);
        case kAsyncImageReadyMessage:
            window->OnAsyncImageReady(static_cast<ULONG_PTR>(wParam));
            return 0;
        case WM_TIMER:
            if (window->OnHiddenTextTimer(wParam)) return 0;
            break;
        case WM_COMMAND:
            if (HIWORD(wParam) == BN_CLICKED && lParam != 0) {
                window->OnPageCommand(reinterpret_cast<HWND>(lParam));
                return 0;
            }
            break;
        case WM_MOUSEACTIVATE:
            if (window->Content().kind == PreviewContentKind::Text) return MA_NOACTIVATE;
            return DefWindowProcW(hwnd, message, wParam, lParam);
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT: {
            PAINTSTRUCT paint{};
            auto deviceContext = ::BeginPaint(hwnd, &paint);
            RECT clientRect{};
            ::GetClientRect(hwnd, &clientRect);
            const auto oldFont = ::SelectObject(deviceContext, PreviewFont());
            ::SetTextColor(deviceContext, RGB(25, 34, 51));
            if (window->Content().kind == PreviewContentKind::Image) {
                DrawPreviewImage(deviceContext, clientRect, window->RequestImage());
            } else {
                DrawPreviewText(deviceContext, clientRect, window->Content());
            }
            ::SelectObject(deviceContext, oldFont);
            ::EndPaint(hwnd, &paint);
            return 0;
        }
        default:
            return DefWindowProcW(hwnd, message, wParam, lParam);
    }
    return DefWindowProcW(hwnd, message, wParam, lParam);
}

ATOM RegisterClassFromRequest(const PreviewWindowClassRequest& request) {
    WNDCLASSW windowClass{};
    windowClass.style = request.style;
    windowClass.lpfnWndProc = request.windowProcedure != nullptr ? request.windowProcedure : DefWindowProcW;
    windowClass.hInstance = request.instance;
    windowClass.lpszClassName = request.className.c_str();

    ::SetLastError(ERROR_SUCCESS);
    const auto registeredClass = ::RegisterClassW(&windowClass);
    if (registeredClass != 0) {
        return registeredClass;
    }

    return ::GetLastError() == ERROR_CLASS_ALREADY_EXISTS ? static_cast<ATOM>(1) : 0;
}

HWND CreateWindowFromRequest(const PreviewWindowCreateRequest& request) {
    return ::CreateWindowExW(request.exStyle, request.className.c_str(), request.windowTitle.c_str(),
                             request.style, request.x, request.y, request.width, request.height, nullptr,
                             nullptr, request.instance, request.userData);
}

void ApplyVisibilityRequest(const PreviewWindowVisibilityRequest& request) {
    if (request.window == nullptr) {
        return;
    }

    ::SetWindowPos(request.window, request.insertAfter, request.x, request.y, request.width,
                   request.height, request.setWindowPosFlags);
}

void RequestImmediateRepaint(HWND window, const PreviewWindowPlatformHooks& hooks) {
    if (window == nullptr) {
        return;
    }

    ::RedrawWindow(window, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW | RDW_ERASE | RDW_FRAME);
    if (hooks.updateWindow) {
        hooks.updateWindow(window);
    }
}

}  // namespace

PreviewWindow::PreviewWindow(PreviewWindowCallbacks callbacks,
                             PreviewWindowPlatformHooks platformHooks)
    : callbacks_(std::move(callbacks)), platformHooks_(std::move(platformHooks)) {}

PreviewWindow::~PreviewWindow() {
    AsyncImageCache::Shared().Cancel(imageClientId_);
    if (ownsWindow_ && hwnd_ != nullptr && ::IsWindow(hwnd_)) ::DestroyWindow(hwnd_);
}

void PreviewWindow::CancelImageRequest() {
    AsyncImageCache::Shared().Cancel(imageClientId_);
    imageClientId_ = AsyncImageCache::NewClientId();
}

std::shared_ptr<const DecodedImage> PreviewWindow::RequestImage() const {
    if (!visible_ || Content().kind != PreviewContentKind::Image) return {};
    return AsyncImageCache::Shared().Request(
        {Content().imagePath, fallbackImagePath_, imageStoreRoot_, imageMaxWidth_, imageMaxHeight_, kPreviewSurface},
        hwnd_, imageClientId_);
}

void PreviewWindow::OnAsyncImageReady(const ULONG_PTR client) {
    if (client != imageClientId_ || !visible_ || Content().kind != PreviewContentKind::Image) return;
    if (anchorRect_ && RequestImage()) MoveImage(*anchorRect_, imageMaxWidth_, imageMaxHeight_);
    ::InvalidateRect(hwnd_, nullptr, FALSE);
}

void PreviewWindow::OnNativeWindowDestroyed() {
    CancelHiddenTextTimer();
    CancelImageRequest();
    textControl_ = nullptr;
    previousPageControl_ = nullptr;
    nextPageControl_ = nullptr;
    hwnd_ = nullptr;
    visible_ = false;
    ownsWindow_ = false;
    ReleaseText();
}

bool PreviewWindow::Create(HINSTANCE instance) {
    instance_ = instance;
    platformState_.lastClassRequest = BuildClassRequest(instance_);
    const auto createRequest = BuildCreateRequest(instance_);
    platformState_.lastCreateRequest = createRequest;

    if (platformHooks_.createWindow) {
        hwnd_ = platformHooks_.createWindow(instance_);
        created_ = hwnd_ != nullptr;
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
    return created_;
}

bool PreviewWindow::IsCreated() const noexcept {
    return created_;
}

bool PreviewWindow::IsVisible() const noexcept {
    return visible_;
}

void PreviewWindow::SetImageStoreRoot(std::wstring root) {
    if (imageStoreRoot_ == root) return;
    CancelImageRequest();
    imageStoreRoot_ = std::move(root);
    if (visible_ && Content().kind == PreviewContentKind::Image && hwnd_ != nullptr) {
        RequestImmediateRepaint(hwnd_, platformHooks_);
    }
}

const std::wstring& PreviewWindow::ImageStoreRoot() const noexcept {
    return imageStoreRoot_;
}

void PreviewWindow::ShowTextPage(bool mayKeepFirstPage) {
    const auto content = content_; // Keep the page alive across native edit notifications.
    const auto body = content->Body();
    const size_t start = pageStarts_.back();
    pageEnd_ = start + std::min(kTextPageSize, body.size() - start);
    if (pageEnd_ < body.size() && pageEnd_ > start) {
        const auto before = static_cast<unsigned int>(body[pageEnd_ - 1]);
        const auto after = static_cast<unsigned int>(body[pageEnd_]);
        if ((before == L'\r' && after == L'\n') ||
            (before >= 0xD800 && before <= 0xDBFF && after >= 0xDC00 && after <= 0xDFFF)) {
            --pageEnd_;
        }
    }
    std::wstring text;
    text.reserve(pageEnd_ - start);
    for (size_t i = start; i < pageEnd_; ++i) {
        const auto ch = body[i];
        if (ch == L'\r' || ch == L'\n') {
            if (ch == L'\r' && i + 1 < pageEnd_ && body[i + 1] == L'\n') ++i;
            text += L"\r\n";
        } else {
            text += ch;
        }
    }
    bool keep = false;
    if (mayKeepFirstPage && ::SendMessageW(textControl_, EM_GETSEL, 0, 0) == 0 &&
        ::SendMessageW(textControl_, EM_GETFIRSTVISIBLELINE, 0, 0) == 0 &&
        !::SendMessageW(textControl_, EM_GETMODIFY, 0, 0) && !::SendMessageW(textControl_, EM_CANUNDO, 0, 0)) {
        // One extra unit detects a longer native value with the same prefix. Never compare the full body.
        std::wstring current(text.size() + 2, L'\0');
        const auto length = ::GetWindowTextW(textControl_, current.data(), static_cast<int>(current.size()));
        keep = length > 0 && static_cast<size_t>(length) == text.size() && std::equal(text.begin(), text.end(), current.begin());
    }
    if (content_ != content) return;
    if (!keep) ::SetWindowTextW(textControl_, text.c_str());
    if (content_ != content) return;
    if (previousPageControl_ != nullptr) ::EnableWindow(previousPageControl_, pageStarts_.size() > 1);
    if (nextPageControl_ != nullptr) ::EnableWindow(nextPageControl_, pageEnd_ < body.size());
}

void PreviewWindow::OnPageCommand(HWND control) {
    if (!visible_ || Content().kind != PreviewContentKind::Text || pageStarts_.empty()) return;
    if (control == nextPageControl_ && pageEnd_ < Content().Body().size()) {
        pageStarts_.push_back(pageEnd_);
    } else if (control == previousPageControl_ && pageStarts_.size() > 1) {
        pageStarts_.pop_back();
    } else {
        return;
    }
    ShowTextPage();
}

void PreviewWindow::ShowText(std::wstring title, std::wstring body, std::optional<RECT> anchor) {
    ShowText(std::move(title), std::make_shared<const std::wstring>(std::move(body)), anchor);
}

void PreviewWindow::ShowText(std::wstring title, std::shared_ptr<const std::wstring> body, std::optional<RECT> anchor) {
    if (!created_) {
        return;
    }

    if (Content().kind == PreviewContentKind::Image && visible_) CancelImageRequest();
    const bool mayKeepFirstPage = !visible_ && body && body->size() > kTextPageSize &&
        Content().textBody == body && pageStarts_.size() == 1;
    anchorRect_ = anchor;
    auto request = std::make_shared<PreviewWindowShowRequest>();
    request->kind = PreviewContentKind::Text;
    request->title = std::move(title);
    request->textBody = std::move(body);
    request->metrics = {kDefaultPreviewWidth, kDefaultPreviewHeight};
    if (anchor) {
        const auto position = ResolvePreviewPosition(*anchor, request->metrics);
        request->x = position.x;
        request->y = position.y;
    }
    CancelHiddenTextTimer();
    content_ = request;
    visible_ = true;

    if (hwnd_ != nullptr && ::IsWindow(hwnd_)) {
        const bool paged = request->Body().size() > kTextPageSize;
        const int width = kDefaultPreviewWidth - 2 * kPreviewPadding;
        const int height = kDefaultPreviewHeight - (kPreviewPadding + 36) - kPreviewPadding - (paged ? 32 : 0);
        if (textControl_ == nullptr) {
            textControl_ = ::CreateWindowExW(0, L"EDIT", L"", WS_CHILD | WS_VSCROLL | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL,
                kPreviewPadding, kPreviewPadding + 36, width, height, hwnd_, nullptr, instance_, nullptr);
            if (textControl_ != nullptr) {
                ::SendMessageW(textControl_, WM_SETFONT, reinterpret_cast<WPARAM>(PreviewFont()), FALSE);
                ::SendMessageW(textControl_, EM_SETLIMITTEXT, 0, 0);
            }
        }
        if (textControl_ != nullptr) {
            if (paged && previousPageControl_ == nullptr) {
                previousPageControl_ = ::CreateWindowExW(0, L"BUTTON", UiText(L"Previous", L"上一页"),
                    WS_CHILD | BS_PUSHBUTTON, kPreviewPadding, 200, 100, 26, hwnd_, nullptr, instance_, nullptr);
                nextPageControl_ = ::CreateWindowExW(0, L"BUTTON", UiText(L"Next", L"下一页"),
                    WS_CHILD | BS_PUSHBUTTON, kDefaultPreviewWidth - kPreviewPadding - 100, 200, 100, 26,
                    hwnd_, nullptr, instance_, nullptr);
                if (previousPageControl_) ::SendMessageW(previousPageControl_, WM_SETFONT, reinterpret_cast<WPARAM>(PreviewFont()), FALSE);
                if (nextPageControl_) ::SendMessageW(nextPageControl_, WM_SETFONT, reinterpret_cast<WPARAM>(PreviewFont()), FALSE);
            }
            RECT bounds{};
            const bool resize = !::GetWindowRect(textControl_, &bounds) || bounds.right - bounds.left != width ||
                bounds.bottom - bounds.top != height;
            // Resizing a multiline EDIT rewraps its current text. When leaving a long
            // page, install the shorter replacement first, even allowing for CRLF expansion.
            const bool resizeAfter = resize && !paged &&
                ::GetWindowTextLengthW(textControl_) > static_cast<int>(2 * request->Body().size());
            const auto resizeEdit = [&] {
                ::SetWindowPos(textControl_, nullptr, 0, 0, width, height, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
            };
            if (resize && !resizeAfter) resizeEdit();
            if (previousPageControl_) ::ShowWindow(previousPageControl_, paged ? SW_SHOWNA : SW_HIDE);
            if (nextPageControl_) ::ShowWindow(nextPageControl_, paged ? SW_SHOWNA : SW_HIDE);
            pageStarts_.assign(1, 0);
            ShowTextPage(mayKeepFirstPage);
            if (content_ != request) return;
            if (resizeAfter) resizeEdit();
            ::ShowWindow(textControl_, SW_SHOWNA);
        }
    }

    ApplyShow(request, request->title.c_str());
}

void PreviewWindow::ApplyShow(const std::shared_ptr<const PreviewWindowShowRequest>& request, const wchar_t* caption) {
    const auto visibilityRequest = BuildVisibilityRequest(*request);
    platformState_.lastShowRequest = request;
    if (request->kind == PreviewContentKind::Image) CancelHiddenTextTimer();
    ++platformState_.showRequestCount;
    platformState_.lastVisibilityRequest = visibilityRequest;
    if (platformHooks_.applyVisibilityRequest) {
        platformHooks_.applyVisibilityRequest(visibilityRequest);
    } else {
        ApplyVisibilityRequest(visibilityRequest);
    }

    if (hwnd_ != nullptr) {
        ::SetWindowTextW(hwnd_, caption);
        RequestImmediateRepaint(hwnd_, platformHooks_);
    }

    if (callbacks_.onShow) {
        callbacks_.onShow(*request);
    }
}

void PreviewWindow::MoveText(const RECT& anchorRect) {
    if (!created_ || !visible_ || Content().kind != PreviewContentKind::Text) return;
    anchorRect_ = anchorRect;
    const auto position = ResolvePreviewPosition(anchorRect, Content().metrics);
    PreviewWindowVisibilityRequest request;
    request.window = hwnd_;
    request.showCommand = SW_SHOWNOACTIVATE;
    request.insertAfter = HWND_TOPMOST;
    request.x = position.x;
    request.y = position.y;
    request.width = Content().metrics.width;
    request.height = Content().metrics.height;
    request.setWindowPosFlags = SWP_SHOWWINDOW | SWP_NOACTIVATE | SWP_NOSIZE | SWP_NOREDRAW;
    platformState_.lastVisibilityRequest = request;
    if (platformHooks_.applyVisibilityRequest) platformHooks_.applyVisibilityRequest(request);
    else ApplyVisibilityRequest(request);
}

void PreviewWindow::ShowImage(std::wstring imagePath) {
    ShowImage(std::move(imagePath),
              kDefaultPreviewWidth,
              kDefaultPreviewHeight,
              kDefaultPreviewWidth,
              kDefaultPreviewHeight);
}

void PreviewWindow::ShowImage(std::wstring imagePath,
                              int sourceWidth,
                              int sourceHeight,
                              int maxWidth,
                              int maxHeight) {
    if (!created_) {
        return;
    }

    CancelImageRequest();
    if (textControl_ != nullptr) ::ShowWindow(textControl_, SW_HIDE);
    if (previousPageControl_) ::ShowWindow(previousPageControl_, SW_HIDE);
    if (nextPageControl_) ::ShowWindow(nextPageControl_, SW_HIDE);
    anchorRect_.reset();
    fallbackImagePath_.clear();
    imageMaxWidth_ = maxWidth;
    imageMaxHeight_ = maxHeight;
    auto request = std::make_shared<PreviewWindowShowRequest>();
    request->kind = PreviewContentKind::Image;
    request->imagePath = std::move(imagePath);
    request->metrics = ThumbnailWorker::ClampForPreview(sourceWidth, sourceHeight, maxWidth, maxHeight);
    content_ = request;
    visible_ = true;
    ApplyShow(request, L"");
}

void PreviewWindow::ShowImage(std::wstring imagePath, const RECT& anchorRect, const int maxWidth, const int maxHeight,
                              std::wstring fallbackPath) {
    if (!created_) {
        return;
    }

    CancelImageRequest();
    if (textControl_ != nullptr) ::ShowWindow(textControl_, SW_HIDE);
    if (previousPageControl_) ::ShowWindow(previousPageControl_, SW_HIDE);
    if (nextPageControl_) ::ShowWindow(nextPageControl_, SW_HIDE);
    anchorRect_ = anchorRect;
    imageMaxWidth_ = maxWidth;
    imageMaxHeight_ = maxHeight;
    fallbackImagePath_ = std::move(fallbackPath);
    const auto readyImage = AsyncImageCache::Shared().Request(
        {imagePath, fallbackImagePath_, imageStoreRoot_, maxWidth, maxHeight, kPreviewSurface}, hwnd_, imageClientId_);
    const auto metrics = ThumbnailWorker::ClampForPreview(
        readyImage ? readyImage->sourceWidth : kDefaultPreviewWidth,
        readyImage ? readyImage->sourceHeight : kDefaultPreviewHeight, maxWidth, maxHeight);
    const auto position = ResolvePreviewPosition(anchorRect, metrics);

    auto request = std::make_shared<PreviewWindowShowRequest>();
    request->kind = PreviewContentKind::Image;
    request->imagePath = std::move(imagePath);
    request->metrics = metrics;
    request->x = position.x;
    request->y = position.y;
    content_ = request;
    visible_ = true;
    ApplyShow(request, UiText(L"WinClipboardX Preview", L"WinClipboardX 预览"));
}

void PreviewWindow::MoveImage(const RECT& anchorRect, const int maxWidth, const int maxHeight) {
    if (!created_ || !visible_ || Content().kind != PreviewContentKind::Image) {
        return;
    }

    if (imageMaxWidth_ != maxWidth || imageMaxHeight_ != maxHeight) CancelImageRequest();
    anchorRect_ = anchorRect;
    imageMaxWidth_ = maxWidth;
    imageMaxHeight_ = maxHeight;
    const auto image = RequestImage();
    const auto metrics = image ? ThumbnailWorker::ClampForPreview(image->sourceWidth, image->sourceHeight, maxWidth, maxHeight)
                               : Content().metrics;
    const bool sameSize = SameMetrics(Content().metrics, metrics);
    if (!sameSize) {
        auto resized = std::make_shared<PreviewContent>(Content());
        resized->metrics = metrics;
        content_ = std::move(resized); // Keep the original show request immutable.
    }

    const auto position = ResolvePreviewPosition(anchorRect, metrics);
    PreviewWindowVisibilityRequest visibilityRequest;
    visibilityRequest.window = hwnd_;
    visibilityRequest.showCommand = SW_SHOWNOACTIVATE;
    visibilityRequest.insertAfter = HWND_TOPMOST;
    visibilityRequest.x = position.x;
    visibilityRequest.y = position.y;
    visibilityRequest.width = metrics.width;
    visibilityRequest.height = metrics.height;
    visibilityRequest.setWindowPosFlags = SWP_SHOWWINDOW | SWP_NOACTIVATE;
    if (sameSize) visibilityRequest.setWindowPosFlags |= SWP_NOSIZE | SWP_NOREDRAW;
    platformState_.lastVisibilityRequest = visibilityRequest;

    if (platformHooks_.applyVisibilityRequest) {
        platformHooks_.applyVisibilityRequest(visibilityRequest);
    } else {
        ApplyVisibilityRequest(visibilityRequest);
    }
}

void PreviewWindow::CancelHiddenTextTimer() {
    if (hiddenTextTimer_) ::KillTimer(hwnd_, std::exchange(hiddenTextTimer_, 0));
}

void PreviewWindow::ReleaseText() {
    // Both owners share an immutable request. Copies kept by callbacks must stay valid.
    if (Content().kind == PreviewContentKind::Text) content_.reset();
    if (platformState_.lastShowRequest && platformState_.lastShowRequest->kind == PreviewContentKind::Text)
        platformState_.lastShowRequest.reset();
    std::vector<size_t>{}.swap(pageStarts_);
    pageEnd_ = 0;
    if (textControl_) ::SetWindowTextW(textControl_, L""); // The hidden EDIT still owns its formatted page.
}

bool PreviewWindow::OnHiddenTextTimer(UINT_PTR id) {
    if (!hiddenTextTimer_ || id != hiddenTextTimer_) return false;
    CancelHiddenTextTimer();
    if (!visible_ && Content().kind == PreviewContentKind::Text) ReleaseText();
    return true;
}

void PreviewWindow::Hide() {
    if (!visible_) {
        return;
    }
    if (Content().kind == PreviewContentKind::Image) CancelImageRequest();

    visible_ = false;
    ++platformState_.hideRequestCount;

    const auto request = BuildHideRequest();
    platformState_.lastVisibilityRequest = request;
    if (platformHooks_.applyVisibilityRequest) {
        platformHooks_.applyVisibilityRequest(request);
    } else {
        ApplyVisibilityRequest(request);
    }

    // Keep the weak snapshot and first page reusable across brief hides. Small bodies need no timer.
    if (!visible_ && !hiddenTextTimer_ && Content().kind == PreviewContentKind::Text &&
        Content().Body().size() >= kReleaseTextUnits) {
        // KillTimer does not retract queued messages. Give each hide its own ID.
        const auto id = UINT_PTR{0x10000} + static_cast<UINT_PTR>(platformState_.hideRequestCount);
        if (ownsWindow_ && hwnd_ && ::SetTimer(hwnd_, id, kHiddenTextGraceMs, nullptr))
            hiddenTextTimer_ = id;
        else
            ReleaseText();
    }
    if (callbacks_.onHide) {
        callbacks_.onHide();
    }
}

HWND PreviewWindow::Handle() const noexcept {
    return hwnd_;
}

const PreviewContent& PreviewWindow::Content() const noexcept {
    static const PreviewContent empty{};
    return content_ ? *content_ : empty;
}

const std::wstring& PreviewWindow::ImagePath() const noexcept {
    return Content().imagePath;
}

PreviewMetrics PreviewWindow::Metrics() const noexcept {
    return Content().metrics;
}

const PreviewWindowPlatformState& PreviewWindow::PlatformState() const noexcept {
    return platformState_;
}

PreviewWindowClassRequest PreviewWindow::BuildClassRequest(HINSTANCE instance) const {
    PreviewWindowClassRequest request;
    request.instance = instance;
    request.windowProcedure = PreviewWindowProcedure;
    return request;
}

PreviewWindowCreateRequest PreviewWindow::BuildCreateRequest(HINSTANCE instance) const {
    PreviewWindowCreateRequest request;
    request.instance = instance;
    request.windowTitle = UiText(L"WinClipboardX Preview", L"WinClipboardX 预览");
    request.userData = const_cast<PreviewWindow*>(this);
    return request;
}

PreviewWindowVisibilityRequest PreviewWindow::BuildVisibilityRequest(
    const PreviewWindowShowRequest& request) const {
    PreviewWindowVisibilityRequest visibilityRequest;
    visibilityRequest.window = hwnd_;
    visibilityRequest.showCommand = request.activate ? SW_SHOW : SW_SHOWNOACTIVATE;
    visibilityRequest.insertAfter = HWND_TOPMOST;
    visibilityRequest.x = request.x;
    visibilityRequest.y = request.y;
    visibilityRequest.width = request.metrics.width;
    visibilityRequest.height = request.metrics.height;
    visibilityRequest.setWindowPosFlags = SWP_SHOWWINDOW;
    if (request.x == CW_USEDEFAULT || request.y == CW_USEDEFAULT) {
        visibilityRequest.setWindowPosFlags |= SWP_NOMOVE;
    }
    if (!request.activate) {
        visibilityRequest.setWindowPosFlags |= SWP_NOACTIVATE;
    }

    return visibilityRequest;
}

PreviewWindowVisibilityRequest PreviewWindow::BuildHideRequest() const {
    PreviewWindowVisibilityRequest request;
    request.window = hwnd_;
    request.showCommand = SW_HIDE;
    request.setWindowPosFlags = SWP_NOMOVE | SWP_NOSIZE | SWP_HIDEWINDOW | SWP_NOACTIVATE;
    return request;
}

}  // namespace winclipboardx
