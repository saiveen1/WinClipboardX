#include <ostream>
#include <doctest/doctest.h>

#include "ui/AsyncImageCache.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <vector>

namespace {
using namespace winclipboardx;

struct ImageDecodeGate {
    std::mutex mutex;
    std::condition_variable condition;
    bool started = false;
    bool released = false;
    std::vector<std::wstring> decoded;

    std::shared_ptr<DecodedImage> Decode(const ImageDecodeRequest& request) {
        std::unique_lock<std::mutex> lock(mutex);
        decoded.push_back(request.preferredPath);
        if (request.preferredPath == L"active") {
            started = true;
            condition.notify_all();
            condition.wait(lock, [this] { return released; });
        }
        auto image = std::make_shared<DecodedImage>();
        image->width = image->height = image->sourceWidth = image->sourceHeight = 1;
        image->pixels.push_back(0xffffffff);
        return image;
    }

    void Release() {
        { std::lock_guard<std::mutex> lock(mutex); released = true; }
        condition.notify_all();
    }

    bool WaitForStart() {
        std::unique_lock<std::mutex> lock(mutex);
        return condition.wait_for(lock, std::chrono::seconds(2), [this] { return started; });
    }
};

struct ReleaseImageGate {
    ImageDecodeGate& gate;
    ~ReleaseImageGate() { gate.Release(); }
};

struct ImageNotificationWindow {
    HWND window = ::CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0,
        HWND_MESSAGE, nullptr, ::GetModuleHandleW(nullptr), nullptr);
    ~ImageNotificationWindow() { if (window != nullptr) ::DestroyWindow(window); }
};

std::vector<ULONG_PTR> ReadImageNotifications(HWND window) {
    std::vector<ULONG_PTR> clients;
    MSG message{};
    while (::PeekMessageW(&message, window, kAsyncImageReadyMessage, kAsyncImageReadyMessage, PM_REMOVE)) {
        if (message.message == kAsyncImageReadyMessage) clients.push_back(message.wParam);
    }
    return clients;
}
}

TEST_CASE("image cancellation skips obsolete queued decodes and preserves shared requests and prefetches") {
    ImageDecodeGate gate;
    ImageNotificationWindow window;
    REQUIRE(window.window != nullptr);
    AsyncImageCache cache(1024, [&gate](const ImageDecodeRequest& request) { return gate.Decode(request); });
    ReleaseImageGate release{gate};
    const auto firstClient = AsyncImageCache::NewClientId();
    const auto secondClient = AsyncImageCache::NewClientId();

    cache.Request({L"active"}, nullptr, 0);
    REQUIRE(gate.WaitForStart());
    cache.Request({L"obsolete"}, window.window, firstClient);
    cache.Request({L"shared"}, window.window, firstClient);
    cache.Request({L"shared"}, window.window, secondClient);
    cache.Request({L"prefetched"}, nullptr, 0);
    cache.Request({L"prefetched"}, window.window, firstClient);
    cache.Cancel(firstClient);
    gate.Release();
    cache.WaitForIdle();

    CHECK(gate.decoded == std::vector<std::wstring>{L"active", L"shared", L"prefetched"});
    CHECK(cache.Request({L"shared"}, nullptr, 0) != nullptr);
    CHECK(cache.Request({L"prefetched"}, nullptr, 0) != nullptr);
    MSG message{};
    int notificationCount = 0;
    while (::PeekMessageW(&message, window.window, kAsyncImageReadyMessage, kAsyncImageReadyMessage, PM_REMOVE)) {
        // PeekMessage also returns WM_QUIT left by earlier window tests, regardless of this filter.
        if (message.message == WM_QUIT) continue;
        CHECK(message.message == kAsyncImageReadyMessage);
        CHECK(message.wParam == secondClient);
        ++notificationCount;
    }
    CHECK(notificationCount == 1);

    CHECK(cache.Request({L"obsolete"}, nullptr, 0) == nullptr);
    cache.WaitForIdle();
    CHECK(gate.decoded.back() == L"obsolete");
    CHECK(cache.Request({L"obsolete"}, nullptr, 0) != nullptr);
}

TEST_CASE("px1593 image cache retries once and notifies the subscriber without another paint") {
    for (const bool recovers : {false, true}) {
        ImageNotificationWindow window;
        REQUIRE(window.window != nullptr);
        int calls = 0;
        ImageDecodeGate decoder;
        AsyncImageCache cache(1024, [&](const ImageDecodeRequest& request) -> std::shared_ptr<DecodedImage> {
            // A third call would be a regression; let it finish so the test still reaches its assertions.
            if (++calls <= (recovers ? 1 : 2)) return {};
            return decoder.Decode(request);
        }, std::chrono::milliseconds(1));
        const auto client = AsyncImageCache::NewClientId();
        const ImageDecodeRequest request{L"retry-image"};
        CHECK(cache.Request(request, window.window, client) == nullptr);
        cache.WaitForIdle(); // No request or repaint before the automatic retry finishes.
        CHECK(calls == 2);
        const auto expected = recovers ? std::vector<ULONG_PTR>{client} : std::vector<ULONG_PTR>{};
        CHECK(ReadImageNotifications(window.window) == expected);
        CHECK(cache.ResidentBytes() == (recovers ? sizeof(std::uint32_t) : 0));
        for (int paint = 0; paint < 20; ++paint)
            CHECK(static_cast<bool>(cache.Request(request, window.window, client)) == recovers);
        cache.WaitForIdle();
        CHECK(calls == 2);
        CHECK(ReadImageNotifications(window.window).empty());
    }
}

TEST_CASE("px1593 cancelling a scheduled image retry drops only the cancelled subscribers") {
    for (const bool shared : {false, true}) {
        ImageNotificationWindow window;
        REQUIRE(window.window != nullptr);
        ImageDecodeGate initial, barrier;
        int calls = 0;
        AsyncImageCache cache(1024, [&](const ImageDecodeRequest& request) -> std::shared_ptr<DecodedImage> {
            if (request.preferredPath == L"barrier") return barrier.Decode({L"active"});
            if (++calls != 1) return initial.Decode(request);
            initial.Decode({L"active"});
            return {};
        }, std::chrono::milliseconds::zero());
        ReleaseImageGate releaseInitial{initial}, releaseBarrier{barrier};
        const auto cancelled = AsyncImageCache::NewClientId();
        const auto survivor = AsyncImageCache::NewClientId();
        const ImageDecodeRequest request{L"retry-image"};
        cache.Request(request, window.window, cancelled);
        REQUIRE(initial.WaitForStart());
        if (shared) cache.Request(request, window.window, survivor);
        cache.Request({L"barrier"}, nullptr, 0);
        initial.Release();
        // The worker has scheduled the retry behind this unrelated in-flight decode.
        REQUIRE(barrier.WaitForStart());
        cache.Cancel(cancelled);
        barrier.Release();
        cache.WaitForIdle();
        CHECK(calls == (shared ? 2 : 1));
        const auto expected = shared ? std::vector<ULONG_PTR>{survivor} : std::vector<ULONG_PTR>{};
        CHECK(ReadImageNotifications(window.window) == expected);
    }
}
