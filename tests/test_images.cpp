#include <optional>
#include <filesystem>
#include <fstream>
#include <system_error>
#include <vector>

#include <doctest/doctest.h>

#include "storage/ThumbnailWorker.h"
#include "ui/PreviewWindow.h"
#include "ui/UiLanguage.h"

namespace {

class ScopedTempDir {
public:
    explicit ScopedTempDir(const std::wstring& leaf)
        : path_(std::filesystem::temp_directory_path() / L"winclipboardx-tests" / leaf) {
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
        std::filesystem::create_directories(path_);
    }

    ~ScopedTempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
    }

    const std::filesystem::path& Path() const {
        return path_;
    }

private:
    std::filesystem::path path_;
};

void WriteSolidBmpFile(const std::filesystem::path& path, const int width, const int height, const COLORREF color) {
    BITMAPFILEHEADER fileHeader{};
    BITMAPINFOHEADER infoHeader{};
    const int bytesPerPixel = 3;
    const int rowStride = ((width * bytesPerPixel) + 3) & ~3;
    const int pixelBytes = rowStride * height;

    fileHeader.bfType = 0x4D42;
    fileHeader.bfOffBits = sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER);
    fileHeader.bfSize = fileHeader.bfOffBits + pixelBytes;

    infoHeader.biSize = sizeof(BITMAPINFOHEADER);
    infoHeader.biWidth = width;
    infoHeader.biHeight = height;
    infoHeader.biPlanes = 1;
    infoHeader.biBitCount = 24;
    infoHeader.biCompression = BI_RGB;
    infoHeader.biSizeImage = pixelBytes;

    std::vector<unsigned char> pixels(static_cast<size_t>(pixelBytes), 0);
    for (int y = 0; y < height; ++y) {
        auto* row = pixels.data() + (static_cast<size_t>(y) * static_cast<size_t>(rowStride));
        for (int x = 0; x < width; ++x) {
            row[x * bytesPerPixel + 0] = GetBValue(color);
            row[x * bytesPerPixel + 1] = GetGValue(color);
            row[x * bytesPerPixel + 2] = GetRValue(color);
        }
    }

    std::ofstream stream(path, std::ios::binary);
    stream.write(reinterpret_cast<const char*>(&fileHeader), sizeof(fileHeader));
    stream.write(reinterpret_cast<const char*>(&infoHeader), sizeof(infoHeader));
    stream.write(reinterpret_cast<const char*>(pixels.data()), static_cast<std::streamsize>(pixels.size()));
}

void WriteFixtureFile(const std::filesystem::path& path, const std::vector<unsigned char>& bytes) {
    std::ofstream stream(path, std::ios::binary);
    stream.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
}

void PumpMessages(const int iterations = 12, const int delayMs = 20) {
    for (int index = 0; index < iterations; ++index) {
        MSG message{};
        while (::PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
            ::TranslateMessage(&message);
            ::DispatchMessageW(&message);
        }
        ::Sleep(delayMs);
    }
}

}  // namespace

TEST_CASE("image thumbnail worker maps original paths into thumbs paths") {
    CHECK(winclipboardx::ThumbnailWorker::ThumbPathForTest(L"images\\original\\abc.png") ==
          L"images\\thumbs\\abc.png");
    CHECK(winclipboardx::ThumbnailWorker::ThumbPathForTest(L"images/original/2026/04/abc.png") ==
          L"images\\thumbs\\2026\\04\\abc.png");
}

TEST_CASE("image preview metrics clamp oversized sources without upscaling smaller ones") {
    const auto clamped = winclipboardx::ThumbnailWorker::ClampForPreview(3840, 2160, 800, 600);
    CHECK(clamped.width == 800);
    CHECK(clamped.height == 450);

    const auto unchanged = winclipboardx::ThumbnailWorker::ClampForPreview(320, 200, 800, 600);
    CHECK(unchanged.width == 320);
    CHECK(unchanged.height == 200);

    const auto invalid = winclipboardx::ThumbnailWorker::ClampForPreview(0, 2160, 800, 600);
    CHECK(invalid.width == 0);
    CHECK(invalid.height == 0);
}

TEST_CASE("image preview window create remains headless until real ui integration") {
    winclipboardx::PreviewWindow window;

    CHECK(window.Create(nullptr) == true);
    CHECK(window.IsCreated() == true);
    CHECK(window.Handle() == nullptr);
    CHECK(window.IsVisible() == false);
}

TEST_CASE("image preview window exposes Win32-flavored create and visibility requests through headless hooks") {
    const auto instance = reinterpret_cast<HINSTANCE>(0x1804);
    const auto hwnd = reinterpret_cast<HWND>(0x2804);

    std::optional<winclipboardx::PreviewWindowClassRequest> classRequest;
    std::optional<winclipboardx::PreviewWindowCreateRequest> createRequest;
    std::vector<winclipboardx::PreviewWindowShowRequest> showRequests;
    std::vector<winclipboardx::PreviewWindowVisibilityRequest> visibilityRequests;
    std::vector<HWND> updatedWindows;
    int hideRequests = 0;

    winclipboardx::PreviewWindowCallbacks callbacks;
    callbacks.onShow = [&showRequests](const winclipboardx::PreviewWindowShowRequest& request) {
        showRequests.push_back(request);
    };
    callbacks.onHide = [&hideRequests]() {
        ++hideRequests;
    };

    winclipboardx::PreviewWindowPlatformHooks hooks;
    hooks.registerWindowClass =
        [&classRequest](const winclipboardx::PreviewWindowClassRequest& request) {
            classRequest = request;
            return static_cast<ATOM>(1);
        };
    hooks.createWindowFromRequest =
        [&createRequest, hwnd](const winclipboardx::PreviewWindowCreateRequest& request) {
            createRequest = request;
            return hwnd;
        };
    hooks.applyVisibilityRequest =
        [&visibilityRequests](const winclipboardx::PreviewWindowVisibilityRequest& request) {
            visibilityRequests.push_back(request);
            return true;
        };
    hooks.updateWindow = [&updatedWindows](HWND handle) {
        updatedWindows.push_back(handle);
    };

    winclipboardx::PreviewWindow window(callbacks, hooks);

    REQUIRE(window.Create(instance) == true);
    REQUIRE(classRequest.has_value());
    CHECK(classRequest->instance == instance);
    CHECK(classRequest->className == L"WinClipboardX.PreviewWindow");
    CHECK(classRequest->windowProcedure != nullptr);
    CHECK(classRequest->style == static_cast<UINT>(CS_HREDRAW | CS_VREDRAW));

    REQUIRE(createRequest.has_value());
    CHECK(createRequest->instance == instance);
    CHECK(createRequest->className == classRequest->className);
    CHECK(createRequest->windowTitle == winclipboardx::UiText(L"WinClipboardX Preview", L"WinClipboardX 预览"));
    CHECK((createRequest->style & WS_POPUP) != 0U);
    CHECK((createRequest->exStyle & WS_EX_TOOLWINDOW) != 0U);
    CHECK((createRequest->exStyle & WS_EX_TOPMOST) != 0U);
    CHECK((createRequest->exStyle & WS_EX_NOACTIVATE) != 0U);

    REQUIRE(window.PlatformState().lastClassRequest.has_value());
    CHECK(window.PlatformState().lastClassRequest->className == classRequest->className);
    REQUIRE(window.PlatformState().lastCreateRequest.has_value());
    CHECK(window.PlatformState().lastCreateRequest->windowTitle == createRequest->windowTitle);
    CHECK(window.Handle() == hwnd);

    window.ShowImage(L"images\\original\\abc.png", 3840, 2160, 800, 600);

    REQUIRE(visibilityRequests.size() == 1);
    CHECK(visibilityRequests.back().window == hwnd);
    CHECK(visibilityRequests.back().showCommand == SW_SHOWNOACTIVATE);
    CHECK(visibilityRequests.back().insertAfter == HWND_TOPMOST);
    CHECK(visibilityRequests.back().width == 800);
    CHECK(visibilityRequests.back().height == 450);
    CHECK((visibilityRequests.back().setWindowPosFlags & SWP_SHOWWINDOW) != 0U);
    CHECK((visibilityRequests.back().setWindowPosFlags & SWP_NOACTIVATE) != 0U);
    CHECK((visibilityRequests.back().setWindowPosFlags & SWP_NOMOVE) != 0U);
    CHECK((visibilityRequests.back().setWindowPosFlags & SWP_NOSIZE) == 0U);

    REQUIRE(showRequests.size() == 1);
    CHECK(showRequests.back().activate == false);
    CHECK(showRequests.back().imagePath == L"images\\original\\abc.png");
    CHECK(showRequests.back().metrics.width == 800);
    CHECK(showRequests.back().metrics.height == 450);
    CHECK(updatedWindows == std::vector<HWND>{hwnd});

    CHECK(window.PlatformState().showRequestCount == 1);
    REQUIRE(window.PlatformState().lastShowRequest != nullptr);
    CHECK(window.PlatformState().lastShowRequest->imagePath == L"images\\original\\abc.png");

    window.Hide();

    REQUIRE(visibilityRequests.size() == 2);
    CHECK(visibilityRequests.back().window == hwnd);
    CHECK(visibilityRequests.back().showCommand == SW_HIDE);
    CHECK((visibilityRequests.back().setWindowPosFlags & SWP_HIDEWINDOW) != 0U);
    CHECK((visibilityRequests.back().setWindowPosFlags & SWP_NOACTIVATE) != 0U);
    CHECK(hideRequests == 1);
    CHECK(window.PlatformState().hideRequestCount == 1);
    CHECK(window.IsVisible() == false);
}

TEST_CASE("image preview window emits non-activating show and hide requests") {
    std::vector<winclipboardx::PreviewWindowShowRequest> showRequests;
    int hideRequests = 0;

    winclipboardx::PreviewWindowCallbacks callbacks;
    callbacks.onShow = [&showRequests](const winclipboardx::PreviewWindowShowRequest& request) {
        showRequests.push_back(request);
    };
    callbacks.onHide = [&hideRequests]() {
        ++hideRequests;
    };

    winclipboardx::PreviewWindow window(callbacks);

    REQUIRE(window.Create(nullptr) == true);

    window.ShowImage(L"images\\original\\abc.png", 3840, 2160, 800, 600);

    REQUIRE(showRequests.size() == 1);
    CHECK(showRequests[0].activate == false);
    CHECK(showRequests[0].imagePath == L"images\\original\\abc.png");
    CHECK(showRequests[0].metrics.width == 800);
    CHECK(showRequests[0].metrics.height == 450);
    CHECK(window.IsVisible() == true);
    CHECK(window.ImagePath() == L"images\\original\\abc.png");
    CHECK(window.Metrics().width == 800);
    CHECK(window.Metrics().height == 450);
    CHECK(window.Handle() == nullptr);

    window.Hide();
    CHECK(window.IsVisible() == false);
    CHECK(hideRequests == 1);

    window.Hide();
    CHECK(hideRequests == 1);
}

TEST_CASE("image preview window repositions an already visible anchored image without reissuing show callbacks") {
    const auto hwnd = reinterpret_cast<HWND>(0x3804);

    std::vector<winclipboardx::PreviewWindowShowRequest> showRequests;
    std::vector<winclipboardx::PreviewWindowVisibilityRequest> visibilityRequests;
    std::vector<HWND> updatedWindows;

    winclipboardx::PreviewWindowCallbacks callbacks;
    callbacks.onShow = [&showRequests](const winclipboardx::PreviewWindowShowRequest& request) {
        showRequests.push_back(request);
    };

    winclipboardx::PreviewWindowPlatformHooks hooks;
    hooks.createWindow = [hwnd](HINSTANCE) {
        return hwnd;
    };
    hooks.applyVisibilityRequest =
        [&visibilityRequests](const winclipboardx::PreviewWindowVisibilityRequest& request) {
            visibilityRequests.push_back(request);
            return true;
        };
    hooks.updateWindow = [&updatedWindows](HWND handle) {
        updatedWindows.push_back(handle);
    };

    winclipboardx::PreviewWindow window(callbacks, hooks);
    REQUIRE(window.Create(nullptr) == true);

    const RECT firstAnchor{100, 120, 220, 240};
    const RECT secondAnchor{160, 120, 280, 240};

    window.ShowImage(L"images\\original\\abc.png", firstAnchor, 520, 420);
    window.MoveImage(secondAnchor, 520, 420);

    REQUIRE(visibilityRequests.size() == 2);
    CHECK(showRequests.size() == 1);
    CHECK(updatedWindows == std::vector<HWND>{hwnd});
    CHECK(window.PlatformState().showRequestCount == 1);
    CHECK(visibilityRequests[1].x != visibilityRequests[0].x);
    CHECK((visibilityRequests[1].setWindowPosFlags & SWP_NOSIZE) != 0U);
    CHECK((visibilityRequests[1].setWindowPosFlags & SWP_NOREDRAW) != 0U);
}

TEST_CASE("image preview window can show through a default headless-safe path when only the image path is known") {
    std::vector<winclipboardx::PreviewWindowShowRequest> showRequests;

    winclipboardx::PreviewWindowCallbacks callbacks;
    callbacks.onShow = [&showRequests](const winclipboardx::PreviewWindowShowRequest& request) {
        showRequests.push_back(request);
    };

    winclipboardx::PreviewWindow window(callbacks);

    REQUIRE(window.Create(nullptr) == true);

    window.ShowImage(L"images\\original\\default-preview.png");

    REQUIRE(showRequests.size() == 1);
    CHECK(showRequests[0].activate == false);
    CHECK(showRequests[0].imagePath == L"images\\original\\default-preview.png");
    CHECK(showRequests[0].metrics.width == 320);
    CHECK(showRequests[0].metrics.height == 240);
    CHECK(window.IsVisible() == true);
    CHECK(window.ImagePath() == L"images\\original\\default-preview.png");
    CHECK(window.Metrics().width == 320);
    CHECK(window.Metrics().height == 240);
}

TEST_CASE("image preview window paints visible non-black pixels on a real hwnd") {
    ScopedTempDir tempDir(L"preview-window-real-hwnd");
    const auto imagePath = tempDir.Path() / L"solid-red.bmp";
    WriteSolidBmpFile(imagePath, 80, 80, RGB(255, 0, 0));

    winclipboardx::PreviewWindow window;
    REQUIRE(window.Create(::GetModuleHandleW(nullptr)) == true);
    REQUIRE(window.Handle() != nullptr);

    window.ShowImage(imagePath.wstring(), 160, 160, 160, 160);
    (void)window.RequestImage();
    winclipboardx::AsyncImageCache::Shared().WaitForIdle();
    PumpMessages(2, 0);

    RECT clientRect{};
    ::GetClientRect(window.Handle(), &clientRect);
    const auto centerX = std::max<LONG>(1, (clientRect.right - clientRect.left) / 2);
    const auto centerY = std::max<LONG>(1, (clientRect.bottom - clientRect.top) / 2);
    const auto deviceContext = ::GetDC(window.Handle());
    REQUIRE(deviceContext != nullptr);
    const auto pixel = ::GetPixel(deviceContext, centerX, centerY);
    ::ReleaseDC(window.Handle(), deviceContext);

    CHECK(pixel != CLR_INVALID);
    CHECK(GetRValue(pixel) > 180);
    CHECK(GetGValue(pixel) < 80);
    CHECK(GetBValue(pixel) < 80);

    ::DestroyWindow(window.Handle());
}

TEST_CASE("image preview window paints visible non-black pixels for a png fixture on a real hwnd") {
    ScopedTempDir tempDir(L"preview-window-real-hwnd-png");
    const auto imagePath = tempDir.Path() / L"solid-red.png";
    WriteFixtureFile(
        imagePath,
        std::vector<unsigned char>{
            0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A, 0x00, 0x00, 0x00, 0x0D, 0x49, 0x48, 0x44, 0x52,
            0x00, 0x00, 0x00, 0x20, 0x00, 0x00, 0x00, 0x20, 0x08, 0x06, 0x00, 0x00, 0x00, 0x73, 0x7A, 0x7A,
            0xF4, 0x00, 0x00, 0x00, 0x01, 0x73, 0x52, 0x47, 0x42, 0x00, 0xAE, 0xCE, 0x1C, 0xE9, 0x00, 0x00,
            0x00, 0x04, 0x67, 0x41, 0x4D, 0x41, 0x00, 0x00, 0xB1, 0x8F, 0x0B, 0xFC, 0x61, 0x05, 0x00, 0x00,
            0x00, 0x09, 0x70, 0x48, 0x59, 0x73, 0x00, 0x00, 0x0E, 0xC3, 0x00, 0x00, 0x0E, 0xC3, 0x01, 0xC7,
            0x6F, 0xA8, 0x64, 0x00, 0x00, 0x00, 0x2C, 0x49, 0x44, 0x41, 0x54, 0x58, 0x47, 0xED, 0xCE, 0x21,
            0x01, 0x00, 0x00, 0x0C, 0x04, 0xA1, 0xEB, 0x5F, 0xFA, 0x17, 0x63, 0x06, 0x81, 0xA7, 0xD5, 0x3E,
            0x09, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x3C,
            0x07, 0xDA, 0x01, 0x54, 0x0D, 0xF8, 0x6A, 0x90, 0x4D, 0xDC, 0x0A, 0x00, 0x00, 0x00, 0x00, 0x49,
            0x45, 0x4E, 0x44, 0xAE, 0x42, 0x60, 0x82,
        });

    winclipboardx::PreviewWindow window;
    REQUIRE(window.Create(::GetModuleHandleW(nullptr)) == true);
    REQUIRE(window.Handle() != nullptr);

    window.ShowImage(imagePath.wstring(), 160, 160, 160, 160);
    (void)window.RequestImage();
    winclipboardx::AsyncImageCache::Shared().WaitForIdle();
    PumpMessages(2, 0);

    RECT clientRect{};
    ::GetClientRect(window.Handle(), &clientRect);
    const auto centerX = std::max<LONG>(1, (clientRect.right - clientRect.left) / 2);
    const auto centerY = std::max<LONG>(1, (clientRect.bottom - clientRect.top) / 2);
    const auto deviceContext = ::GetDC(window.Handle());
    REQUIRE(deviceContext != nullptr);
    const auto pixel = ::GetPixel(deviceContext, centerX, centerY);
    ::ReleaseDC(window.Handle(), deviceContext);

    CHECK(pixel != CLR_INVALID);
    CHECK(GetRValue(pixel) > 180);
    CHECK(GetGValue(pixel) < 80);
    CHECK(GetBValue(pixel) < 80);

    ::DestroyWindow(window.Handle());
}

TEST_CASE("image preview window resolves relative image paths against its configured store root on a real hwnd") {
    ScopedTempDir tempDir(L"preview-window-relative-store-root");
    const auto imagePath = tempDir.Path() / L"images" / L"original" / L"solid-red.bmp";
    std::filesystem::create_directories(imagePath.parent_path());
    WriteSolidBmpFile(imagePath, 80, 80, RGB(255, 0, 0));

    winclipboardx::PreviewWindow window;
    window.SetImageStoreRoot(tempDir.Path().wstring());
    REQUIRE(window.Create(::GetModuleHandleW(nullptr)) == true);
    REQUIRE(window.Handle() != nullptr);

    window.ShowImage(L"images\\original\\solid-red.bmp", 160, 160, 160, 160);
    (void)window.RequestImage();
    winclipboardx::AsyncImageCache::Shared().WaitForIdle();
    PumpMessages(2, 0);

    RECT clientRect{};
    ::GetClientRect(window.Handle(), &clientRect);
    const auto centerX = std::max<LONG>(1, (clientRect.right - clientRect.left) / 2);
    const auto centerY = std::max<LONG>(1, (clientRect.bottom - clientRect.top) / 2);
    const auto deviceContext = ::GetDC(window.Handle());
    REQUIRE(deviceContext != nullptr);
    const auto pixel = ::GetPixel(deviceContext, centerX, centerY);
    ::ReleaseDC(window.Handle(), deviceContext);

    CHECK(pixel != CLR_INVALID);
    CHECK(GetRValue(pixel) > 180);
    CHECK(GetGValue(pixel) < 80);
    CHECK(GetBValue(pixel) < 80);

    ::DestroyWindow(window.Handle());
}
