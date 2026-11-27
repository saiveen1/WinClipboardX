#include <doctest/doctest.h>

#include "app/ClipboardCaptureService.h"
#include "app/RuntimeServices.h"
#include "core/ContentFingerprint.h"
#include "storage/HistoryRepository.h"

#include <atomic>
#include <chrono>
#include <functional>
#include <future>
#include <mutex>
#include <optional>
#include <utility>

namespace {

struct ClipboardRetryFixture {
    std::atomic<bool> canOpen{false};
    std::atomic<int> openCalls{0};
    std::atomic<DWORD> sequence{10};
    std::wstring text = L"Copied while busy";
    std::mutex timerMutex;
    std::function<void()> pendingRetry;
    int scheduledRetries = 0;
    int cancellations = 0;
    const HWND window = reinterpret_cast<HWND>(0x8160);
    winclipboardx::RuntimeServices runtime;

    ClipboardRetryFixture() : runtime(MakeHooks()) {
        runtime.Clipboard().SetMessageWindowHooks({[](HWND) { return true; }, [](HWND) {}});
    }

    winclipboardx::RuntimeServicesHooks MakeHooks() {
        winclipboardx::RuntimeServicesHooks hooks;
        hooks.openDatabase = [](const std::wstring&) { return winclipboardx::Database::OpenInMemory(); };
        hooks.scheduleClipboardRetry = [this](std::function<void()> callback) {
            std::lock_guard<std::mutex> lock(timerMutex);
            ++scheduledRetries;
            pendingRetry = std::move(callback);
        };
        hooks.cancelClipboardRetry = [this] {
            std::lock_guard<std::mutex> lock(timerMutex);
            ++cancellations;
            pendingRetry = {};
        };
        return hooks;
    }

    winclipboardx::ClipboardCaptureOptions CaptureOptions() {
        winclipboardx::ClipboardCaptureOptions options;
        options.clipboardReadApi.openClipboard = [this](HWND) {
            ++openCalls;
            return canOpen.load();
        };
        options.clipboardReadApi.closeClipboard = [] { return true; };
        options.clipboardReadApi.isFormatAvailable = [](UINT format) { return format == CF_UNICODETEXT; };
        options.clipboardReadApi.getClipboardData = [](UINT) { return reinterpret_cast<HANDLE>(0x8161); };
        options.clipboardReadApi.clipboardDataSize = [this](HANDLE) { return (text.size() + 1) * sizeof(wchar_t); };
        options.clipboardReadApi.lockClipboardData = [this](HANDLE) { return text.c_str(); };
        options.clipboardReadApi.unlockClipboardData = [](HANDLE) {};
        options.readImage = [] { return std::optional<winclipboardx::ClipboardImageContent>{}; };
        options.now = [] { return 100LL; };
        return options;
    }

    void Start() {
        winclipboardx::RuntimeServicesOptions options;
        options.databasePath = L"synthetic-clipboard-retry.db";
        options.clipboardMessageWindow = window;
        options.clipboardCapture = CaptureOptions();
        options.clipboardSequenceNumber = [this] { return sequence.load(); };
        REQUIRE(runtime.Start(options));
    }

    void NotifyAndDrain() {
        REQUIRE(runtime.RouteClipboardWindowMessage(window, WM_CLIPBOARDUPDATE));
        runtime.Storage().WaitForIdle();
    }

    std::function<void()> TakeRetry() {
        std::lock_guard<std::mutex> lock(timerMutex);
        return std::exchange(pendingRetry, {});
    }

    bool HasRetry() {
        std::lock_guard<std::mutex> lock(timerMutex);
        return static_cast<bool>(pendingRetry);
    }

    void RetryAndDrain() {
        auto callback = TakeRetry();
        REQUIRE(static_cast<bool>(callback));
        callback();
        runtime.Storage().WaitForIdle();
    }
};

}  // namespace

TEST_CASE("clipboard capture requests retry only when opening the clipboard fails") {
    ClipboardRetryFixture fixture;
    auto database = winclipboardx::Database::OpenInMemory();
    auto options = fixture.CaptureOptions();
    options.clipboardReadApi.isFormatAvailable = [](UINT) { return false; };
    winclipboardx::ClipboardCaptureService capture(*database, options);

    const auto busy = capture.CaptureCurrent();
    CHECK(busy.retryable);
    CHECK_FALSE(busy.Changed());
    CHECK(fixture.openCalls == 1);

    fixture.canOpen = true;
    const auto unsupported = capture.CaptureCurrent();
    CHECK_FALSE(unsupported.retryable);
    CHECK_FALSE(unsupported.Changed());
}

TEST_CASE("clipboard retry captures a temporarily busy clipboard without a second copy event") {
    ClipboardRetryFixture fixture;
    fixture.Start();
    fixture.NotifyAndDrain();
    REQUIRE(fixture.HasRetry());
    CHECK(fixture.openCalls == 1);
    CHECK(fixture.runtime.Storage().Snapshot().activeJobs == 0);

    fixture.canOpen = true;
    fixture.RetryAndDrain();

    winclipboardx::HistoryRepository history(*fixture.runtime.DatabaseHandle());
    const auto rows = history.ListPage(0, 10, L"");
    REQUIRE(rows.size() == 1);
    CHECK(rows.front().textContent == fixture.text);
    CHECK(fixture.openCalls == 2);
    CHECK(fixture.scheduledRetries == 1);
    CHECK_FALSE(fixture.HasRetry());
}

TEST_CASE("clipboard retry stops after four retries when the clipboard remains busy") {
    ClipboardRetryFixture fixture;
    fixture.Start();
    fixture.NotifyAndDrain();

    for (int attempt = 0; attempt < 4; ++attempt) {
        fixture.RetryAndDrain();
    }

    CHECK(fixture.openCalls == 5);
    CHECK(fixture.scheduledRetries == 4);
    CHECK_FALSE(fixture.HasRetry());
    winclipboardx::HistoryRepository history(*fixture.runtime.DatabaseHandle());
    CHECK(history.ListPage(0, 10, L"").empty());
}

TEST_CASE("clipboard retry is canceled on stop and a dispatched stale callback does no work") {
    ClipboardRetryFixture fixture;
    fixture.Start();
    fixture.NotifyAndDrain();
    auto dispatchedRetry = fixture.TakeRetry();
    REQUIRE(static_cast<bool>(dispatchedRetry));
    const auto cancellationsBeforeStop = fixture.cancellations;

    fixture.runtime.Stop();
    CHECK(fixture.cancellations > cancellationsBeforeStop);
    CHECK_FALSE(fixture.HasRetry());
    dispatchedRetry();
    CHECK(fixture.openCalls == 1);
    CHECK_FALSE(fixture.runtime.Storage().Snapshot().running);
}

TEST_CASE("clipboard retry abandons a replaced sequence before its next read") {
    ClipboardRetryFixture fixture;
    fixture.Start();
    fixture.NotifyAndDrain();
    fixture.sequence = 11;
    fixture.canOpen = true;
    fixture.text = L"New copy";
    fixture.RetryAndDrain();

    CHECK(fixture.openCalls == 1);
    CHECK_FALSE(fixture.HasRetry());
    fixture.NotifyAndDrain();
    winclipboardx::HistoryRepository history(*fixture.runtime.DatabaseHandle());
    const auto rows = history.ListPage(0, 10, L"");
    REQUIRE(rows.size() == 1);
    CHECK(rows.front().textContent == L"New copy");
}

TEST_CASE("clipboard retry from an older notification cannot recapture a newer copy") {
    ClipboardRetryFixture fixture;
    fixture.Start();
    fixture.NotifyAndDrain();
    auto oldRetry = fixture.TakeRetry();
    REQUIRE(static_cast<bool>(oldRetry));

    fixture.sequence = 11;
    fixture.canOpen = true;
    fixture.text = L"New copy";
    fixture.NotifyAndDrain();
    const auto readsAfterNewCopy = fixture.openCalls.load();
    oldRetry();
    fixture.runtime.Storage().WaitForIdle();

    CHECK(fixture.openCalls == readsAfterNewCopy);
    CHECK_FALSE(fixture.HasRetry());
    winclipboardx::HistoryRepository history(*fixture.runtime.DatabaseHandle());
    const auto rows = history.ListPage(0, 10, L"");
    REQUIRE(rows.size() == 1);
    CHECK(rows.front().textContent == L"New copy");
}

TEST_CASE("clipboard retry native timer captures busy clipboard data after one notification") {
    std::atomic<int> openCalls{0};
    std::atomic<int> readCalls{0};
    std::promise<void> textRead;
    auto textReadFuture = textRead.get_future();
    const std::wstring text = L"Captured by the native retry timer";
    int notifications = 0;
    const auto window = reinterpret_cast<HWND>(0x8170);
    winclipboardx::RuntimeServicesHooks hooks;
    hooks.openDatabase = [](const std::wstring&) { return winclipboardx::Database::OpenInMemory(); };
    winclipboardx::RuntimeServices runtime(hooks);
    runtime.Clipboard().SetMessageWindowHooks({[](HWND) { return true; }, [](HWND) {}});
    runtime.Clipboard().SetSequenceNumberProvider([] { return DWORD{10}; });

    winclipboardx::RuntimeServicesOptions options;
    options.databasePath = L"synthetic-native-clipboard-retry.db";
    options.clipboardMessageWindow = window;
    options.clipboardSequenceNumber = [] { return DWORD{10}; };
    options.onClipboardChanged = [&] { ++notifications; };
    options.clipboardCapture.clipboardReadApi.openClipboard = [&](HWND) { return ++openCalls > 1; };
    options.clipboardCapture.clipboardReadApi.closeClipboard = [] { return true; };
    options.clipboardCapture.clipboardReadApi.isFormatAvailable = [](UINT format) { return format == CF_UNICODETEXT; };
    options.clipboardCapture.clipboardReadApi.getClipboardData = [](UINT) { return reinterpret_cast<HANDLE>(0x8171); };
    options.clipboardCapture.clipboardReadApi.clipboardDataSize = [&](HANDLE) { return (text.size() + 1) * sizeof(wchar_t); };
    options.clipboardCapture.clipboardReadApi.lockClipboardData = [&](HANDLE) {
        if (++readCalls == 1) textRead.set_value();
        return text.c_str();
    };
    options.clipboardCapture.clipboardReadApi.unlockClipboardData = [](HANDLE) {};
    options.clipboardCapture.readImage = [] { return std::optional<winclipboardx::ClipboardImageContent>{}; };
    options.clipboardCapture.now = [] { return 100LL; };

    REQUIRE(runtime.Start(options));
    REQUIRE(runtime.RouteClipboardWindowMessage(window, WM_CLIPBOARDUPDATE));
    REQUIRE(textReadFuture.wait_for(std::chrono::seconds(1)) == std::future_status::ready);
    runtime.Storage().WaitForIdle();
    REQUIRE(runtime.RouteClipboardWindowMessage(window, runtime.ClipboardCaptureCompletedMessage()));

    winclipboardx::HistoryRepository history(*runtime.DatabaseHandle());
    const auto rows = history.ListPage(0, 10, L"");
    REQUIRE(rows.size() == 1);
    CHECK(rows.front().textContent == text);
    CHECK(openCalls == 2);
    CHECK(readCalls == 1);
    CHECK(notifications == 1);
    runtime.Stop();
}

TEST_CASE("px1593 capture consumes the held snapshot, not the notice or the next copy") {
    using namespace std::chrono_literals;
    ClipboardRetryFixture fixture;
    std::promise<void> opening, release;
    auto opened = opening.get_future();
    auto released = release.get_future();
    bool held = false;
    int heldSamples = 0, notifications = 0, refreshes = 0;
    fixture.runtime.Clipboard().SetTickCountProvider([] { return 100ULL; });
    winclipboardx::RuntimeServicesOptions options;
    options.databasePath = L"synthetic-snapshot.db";
    options.clipboardMessageWindow = fixture.window;
    options.clipboardCapture = fixture.CaptureOptions();
    options.clipboardCapture.replaceRecentDuplicates = false;
    options.onClipboardChanged = [&] { ++notifications; };
    options.clipboardSequenceNumber = [&] {
        if (held) ++heldSamples;
        return fixture.sequence.load();
    };
    options.clipboardCapture.clipboardReadApi.openClipboard = [&](HWND) {
        if (++fixture.openCalls == 1) {
            opening.set_value();
            released.wait();
        }
        held = true;
        return true;
    };
    bool advanceOnClose = false, internal = false, ignoredKey = false;
    SUBCASE("coalesced notices for the same replacement") {}
    SUBCASE("another copy immediately after releasing the snapshot") { advanceOnClose = true; }
    SUBCASE("internal copy replaces a pending external notice") { internal = true; }
    SUBCASE("one-shot internal content marker also consumes the held sequence") { ignoredKey = true; }
    options.clipboardCapture.clipboardReadApi.closeClipboard = [&] {
        held = false;
        if (advanceOnClose) fixture.sequence = 12;
        return true;
    };
    REQUIRE(fixture.runtime.Start(options));
    fixture.runtime.SetClipboardChangedObserver([&] { ++refreshes; });
    REQUIRE(fixture.runtime.RouteClipboardWindowMessage(fixture.window, WM_CLIPBOARDUPDATE));
    const bool began = opened.wait_for(3s) == std::future_status::ready;
    if (began) {
        fixture.sequence = 11;
        fixture.text = L"replacement copy";
        if (ignoredKey) fixture.runtime.Clipboard().TrackInternalTextDedup(winclipboardx::ContentFingerprint::ForText(fixture.text), 5000);
        if (internal) fixture.runtime.Clipboard().TrackInternalClipboardSequence(11);
        if (!advanceOnClose) {
            fixture.runtime.RouteClipboardWindowMessage(fixture.window, WM_CLIPBOARDUPDATE);
            fixture.runtime.RouteClipboardWindowMessage(fixture.window, WM_CLIPBOARDUPDATE);
        }
    }
    release.set_value();
    REQUIRE(began);
    fixture.runtime.Storage().WaitForIdle();
    if (advanceOnClose) fixture.NotifyAndDrain();
    fixture.runtime.RouteClipboardWindowMessage(fixture.window, fixture.runtime.ClipboardCaptureCompletedMessage());
    CHECK(heldSamples >= 1);
    CHECK(notifications == (internal ? 1 : advanceOnClose ? 2 : 3));
    CHECK(refreshes == ((internal || ignoredKey) ? 0 : 1));
    winclipboardx::HistoryRepository history(*fixture.runtime.DatabaseHandle());
    const auto rows = history.ListPage(0, 10, L"");
    CHECK(rows.size() == ((internal || ignoredKey) ? 0 : advanceOnClose ? 2 : 1));
    for (const auto& row : rows) CHECK(row.textContent == L"replacement copy");
    fixture.runtime.Stop();
}

TEST_CASE("px1593 queued retry cannot consume a replacement that arrives while opening") {
    ClipboardRetryFixture fixture;
    bool unknownSequence = false;
    SUBCASE("known sequence changes") {}
    SUBCASE("new notification supersedes the retry when sequence is unavailable") {
        unknownSequence = true;
        fixture.sequence = 0;
    }
    auto options = winclipboardx::RuntimeServicesOptions{};
    options.databasePath = L"synthetic-held-retry.db";
    options.clipboardMessageWindow = fixture.window;
    options.clipboardCapture = fixture.CaptureOptions();
    options.clipboardCapture.replaceRecentDuplicates = false;
    options.clipboardSequenceNumber = [&] { return fixture.sequence.load(); };
    options.clipboardCapture.clipboardReadApi.openClipboard = [&](HWND) {
        if (++fixture.openCalls == 1) return false;
        if (!unknownSequence) fixture.sequence = 11;
        else if (fixture.openCalls == 2) fixture.runtime.RouteClipboardWindowMessage(fixture.window, WM_CLIPBOARDUPDATE);
        return true;
    };
    REQUIRE(fixture.runtime.Start(options));
    fixture.NotifyAndDrain();
    fixture.RetryAndDrain();
    winclipboardx::HistoryRepository history(*fixture.runtime.DatabaseHandle());
    if (!unknownSequence) {
        CHECK(history.ListPage(0, 10, L"").empty());
        fixture.NotifyAndDrain();
    }
    CHECK(history.ListPage(0, 10, L"").size() == 1);
    CHECK_FALSE(fixture.HasRetry());
}
