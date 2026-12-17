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

TEST_CASE("image cancellation discards unclaimed active pixels without evicting a ready preview") {
    ImageDecodeGate gate;
    ImageNotificationWindow window;
    REQUIRE(window.window != nullptr);
    bool thumbnailReady = false;
    AsyncImageCache cache(sizeof(std::uint32_t), [&](const ImageDecodeRequest& request) {
        auto image = gate.Decode(request);
        image->pixels[0] = thumbnailReady ? 0xff112233 : 0xff445566;
        return image;
    });
    ReleaseImageGate release{gate};
    const auto client = AsyncImageCache::NewClientId();
    const ImageDecodeRequest next{L"active", L"original"};
    SUBCASE("quick return to the previous selection") {
        cache.Request({L"previous"}, nullptr, 0);
        cache.WaitForIdle();
        const auto previous = cache.Request({L"previous"}, window.window, client);
        REQUIRE(previous);
        cache.Request(next, window.window, client);
        REQUIRE(gate.WaitForStart());
        cache.Cancel(client);
        gate.Release();
        cache.WaitForIdle();
        CHECK(ReadImageNotifications(window.window).empty());
        CHECK(cache.ResidentBytes() == sizeof(std::uint32_t));
        CHECK(cache.Request({L"previous"}, nullptr, 0) == previous);
        cache.WaitForIdle();
        CHECK(gate.decoded == std::vector<std::wstring>{L"previous", L"active"});
    }
    SUBCASE("a thumbnail becomes available after the original fallback was abandoned") {
        cache.Request(next, window.window, client);
        REQUIRE(gate.WaitForStart());
        cache.Cancel(client);
        gate.Release();
        cache.WaitForIdle();
        CHECK(cache.ResidentBytes() == 0);
        CHECK(ReadImageNotifications(window.window).empty());
        thumbnailReady = true;
        CHECK_FALSE(cache.Request(next, window.window, client));
        cache.WaitForIdle();
        const auto image = cache.Request(next, window.window, client);
        REQUIRE(image);
        CHECK(image->pixels.front() == 0xff112233);
        CHECK(gate.decoded.size() == 2);
        CHECK(ReadImageNotifications(window.window) == std::vector<ULONG_PTR>{client});
    }
}

TEST_CASE("image cancellation preserves an active decode claimed by another window or prefetch") {
    ImageDecodeGate gate;
    ImageNotificationWindow first, second;
    REQUIRE((first.window && second.window));
    AsyncImageCache cache(1024, [&](const ImageDecodeRequest& request) {
        auto image = gate.Decode(request);
        image->pixels[0] = request.background;
        return image;
    });
    ReleaseImageGate release{gate};
    const auto old = AsyncImageCache::NewClientId();
    const auto current = AsyncImageCache::NewClientId();
    const ImageDecodeRequest request{L"active", L"fallback", L"root", 520, 420, RGB(244, 247, 251)};
    cache.Request(request, first.window, old);
    REQUIRE(gate.WaitForStart());
    bool notify = true;
    SUBCASE("existing subscriber survives queue churn") {
        cache.Request(request, second.window, current);
        for (int i = 0; i < 80; ++i) cache.Request({std::to_wstring(i)}, first.window, old);
        cache.Cancel(old);
    }
    SUBCASE("new subscriber joins before completion") {
        cache.Cancel(old);
        cache.Request(request, second.window, current);
    }
    SUBCASE("explicit prefetch survives cancellation") {
        notify = false;
        cache.Request(request, nullptr, 0);
        cache.Cancel(old);
    }
    gate.Release();
    cache.WaitForIdle();
    CHECK(gate.decoded.size() == 1);
    CHECK(ReadImageNotifications(first.window).empty());
    CHECK(ReadImageNotifications(second.window) ==
          (notify ? std::vector<ULONG_PTR>{current} : std::vector<ULONG_PTR>{}));
    const auto image = cache.Request(request, nullptr, 0);
    REQUIRE(image);
    CHECK(image->pixels.front() == request.background);
    auto other = request;
    other.background = RGB(255, 255, 255);
    CHECK_FALSE(cache.Request(other, nullptr, 0));
    cache.WaitForIdle();
    const auto white = cache.Request(other, nullptr, 0);
    REQUIRE(white);
    CHECK(white->pixels.front() == other.background);
    CHECK(cache.Request(request, nullptr, 0) == image);
    CHECK(gate.decoded.size() == 2);
}

TEST_CASE("image cancellation keeps the failed attempt when an active decode has no subscribers left") {
    ImageDecodeGate gate;
    ImageNotificationWindow window;
    REQUIRE(window.window != nullptr);
    int calls = 0;
    AsyncImageCache cache(1024, [&](const ImageDecodeRequest& request) -> std::shared_ptr<DecodedImage> {
        if (++calls == 1) gate.Decode(request);
        return {};
    }, std::chrono::milliseconds::zero());
    ReleaseImageGate release{gate};
    const auto client = AsyncImageCache::NewClientId();
    const ImageDecodeRequest request{L"active"};
    cache.Request(request, window.window, client);
    REQUIRE(gate.WaitForStart());
    cache.Cancel(client);
    gate.Release();
    cache.WaitForIdle();
    REQUIRE(calls == 1);
    for (int i = 0; i < 3; ++i) {
        CHECK_FALSE(cache.Request(request, window.window, client));
        cache.WaitForIdle();
        CHECK(calls == 2);
    }
    CHECK(cache.ResidentBytes() == 0);
    CHECK(ReadImageNotifications(window.window).empty());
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
