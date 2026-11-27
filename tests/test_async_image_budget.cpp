#include <ostream>
#include <doctest/doctest.h>

#include "ui/AsyncImageCache.h"

#include <atomic>

namespace {
using namespace winclipboardx;

struct BudgetNotificationWindow {
    HWND window = ::CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0,
        HWND_MESSAGE, nullptr, ::GetModuleHandleW(nullptr), nullptr);
    ~BudgetNotificationWindow() { if (window != nullptr) ::DestroyWindow(window); }
};

std::shared_ptr<DecodedImage> BudgetImage(int height) {
    auto image = std::make_shared<DecodedImage>();
    image->width = image->sourceWidth = 4;
    image->height = image->sourceHeight = height;
    image->pixels.assign(static_cast<size_t>(image->width) * height, 0xffffffff);
    return image;
}
}  // namespace

TEST_CASE("image larger than the cache budget enters failure cooldown instead of a decode notification loop") {
    BudgetNotificationWindow window;
    REQUIRE(window.window != nullptr);
    std::atomic<int> decodes{0};
    AsyncImageCache cache(32, [&](const ImageDecodeRequest&) {
        ++decodes;
        return BudgetImage(4); // 64 bytes cannot be retained in this 32-byte cache.
    });
    const auto client = AsyncImageCache::NewClientId();
    const ImageDecodeRequest request{L"oversized"};
    CHECK(cache.Request(request, window.window, client) == nullptr);
    cache.WaitForIdle();
    CHECK(cache.ResidentBytes() == 0);

    MSG message{};
    int notifications = 0;
    while (::PeekMessageW(&message, window.window, kAsyncImageReadyMessage, kAsyncImageReadyMessage, PM_REMOVE)) {
        // WM_QUIT from earlier window tests bypasses PeekMessage's message filter.
        if (message.message == WM_QUIT) continue;
        REQUIRE(message.message == kAsyncImageReadyMessage);
        CHECK(message.wParam == client);
        ++notifications;
    }
    CHECK(notifications == 1);

    // The completion repaint and subsequent repaints must not requeue the failed result.
    for (int repaint = 0; repaint < 10; ++repaint)
        CHECK(cache.Request(request, window.window, client) == nullptr);
    cache.WaitForIdle();
    CHECK(decodes == 1);
    CHECK(cache.ResidentBytes() == 0);
    while (::PeekMessageW(&message, window.window, kAsyncImageReadyMessage, kAsyncImageReadyMessage, PM_REMOVE)) {
        if (message.message != WM_QUIT) FAIL("Oversized image posted another decode completion during cooldown");
    }
}

TEST_CASE("image exactly matching the cache byte budget stays reusable") {
    std::atomic<int> decodes{0};
    AsyncImageCache cache(32, [&](const ImageDecodeRequest&) {
        ++decodes;
        return BudgetImage(2);
    });
    const ImageDecodeRequest request{L"exact-budget"};
    CHECK(cache.Request(request, nullptr, 0) == nullptr);
    cache.WaitForIdle();
    const auto image = cache.Request(request, nullptr, 0);
    REQUIRE(image != nullptr);
    CHECK(cache.ResidentBytes() == 32);
    CHECK(cache.Request(request, nullptr, 0) == image);
    CHECK(decodes == 1);
}
