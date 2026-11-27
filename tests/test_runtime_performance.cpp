#include <doctest/doctest.h>
#include "core/ContentFingerprint.h"

#include "app/ClipboardCaptureService.h"
#include "app/RuntimeServices.h"
#include "storage/FavoritesRepository.h"
#include "storage/HistoryRepository.h"
#include "storage/StorageWorker.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <future>
#include <optional>
#include <vector>

namespace {
using namespace std::chrono_literals;

struct RuntimePerformanceDirectory {
    std::filesystem::path path = std::filesystem::temp_directory_path() /
        (L"winclipboardx-runtime-performance-" + std::to_wstring(::GetCurrentProcessId()) + L"-" +
         std::to_wstring(std::chrono::steady_clock::now().time_since_epoch().count()));
    RuntimePerformanceDirectory() { std::filesystem::create_directories(path); }
    ~RuntimePerformanceDirectory() {
        std::error_code error;
        std::filesystem::remove_all(path, error);
    }
};

const winclipboardx::ClipboardBinaryBuffer kSmallPng{
    0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A, 0x00, 0x00, 0x00, 0x0D, 0x49, 0x48, 0x44, 0x52,
    0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x06, 0x00, 0x00, 0x00, 0x1F, 0x15, 0xC4,
    0x89, 0x00, 0x00, 0x00, 0x0D, 0x49, 0x44, 0x41, 0x54, 0x78, 0x9C, 0x63, 0xF8, 0xCF, 0xC0, 0xF0,
    0x1F, 0x00, 0x05, 0x00, 0x01, 0xFF, 0x89, 0x99, 0x3D, 0x1D, 0x00, 0x00, 0x00, 0x00, 0x49, 0x45,
    0x4E, 0x44, 0xAE, 0x42, 0x60, 0x82,
};

void WritePng(const std::filesystem::path& path) {
    std::filesystem::create_directories(path.parent_path());
    std::ofstream output(path, std::ios::binary);
    output.write(reinterpret_cast<const char*>(kSmallPng.data()), kSmallPng.size());
}

winclipboardx::RuntimeServicesHooks InMemoryRuntimeHooks() {
    winclipboardx::RuntimeServicesHooks hooks;
    hooks.openDatabase = [](const std::wstring&) { return winclipboardx::Database::OpenInMemory(); };
    hooks.startClipboardWatcher = [](winclipboardx::ClipboardWatcher& watcher,
        winclipboardx::ClipboardWatcher::Callback callback) { watcher.Start(std::move(callback)); };
    return hooks;
}
}  // namespace

TEST_CASE("runtime observer refreshes only for inserted clipboard content") {
    winclipboardx::RuntimeServices runtime(InMemoryRuntimeHooks());
    winclipboardx::RuntimeServicesOptions options;
    options.databasePath = L"unused";
    std::optional<std::wstring> text;
    options.clipboardCapture.readText = [&] { return text; };
    options.clipboardCapture.readImage = [] { return std::optional<winclipboardx::ClipboardImageContent>{}; };
    int callbacks = 0;
    int refreshes = 0;
    options.onClipboardChanged = [&] { ++callbacks; };
    REQUIRE(runtime.Start(options));
    runtime.SetClipboardChangedObserver([&] { ++refreshes; });
    runtime.Clipboard().NotifyClipboardChanged();
    CHECK(callbacks == 1);
    CHECK(refreshes == 0);
    text = L"synthetic clipboard content";
    runtime.Clipboard().NotifyClipboardChanged();
    CHECK(callbacks == 2);
    CHECK(refreshes == 1);
    runtime.Clipboard().TrackInternalTextDedup(winclipboardx::ContentFingerprint::ForText(*text), 10000);
    runtime.Clipboard().NotifyClipboardChanged();
    CHECK(callbacks == 3);
    CHECK(refreshes == 1);
    runtime.Stop();
}

TEST_CASE("runtime applies duplicate and retention settings without restarting") {
    winclipboardx::RuntimeServices runtime(InMemoryRuntimeHooks());
    winclipboardx::RuntimeServicesOptions options;
    options.databasePath = L"unused";
    options.clipboardCapture.readText = [] { return std::optional<std::wstring>{L"same synthetic value"}; };
    REQUIRE(runtime.Start(options));
    runtime.UpdateCaptureSettings(false, 0);
    runtime.Storage().WaitForIdle();
    runtime.Clipboard().NotifyClipboardChanged();
    runtime.Clipboard().NotifyClipboardChanged();
    winclipboardx::HistoryRepository history(*runtime.DatabaseHandle());
    CHECK(history.ListPage(0, 10, L"").size() == 2);
    runtime.UpdateCaptureSettings(true, 1);
    runtime.Storage().WaitForIdle();
    CHECK(history.ListPage(0, 10, L"").size() == 1);
    runtime.Clipboard().NotifyClipboardChanged();
    CHECK(history.ListPage(0, 10, L"").size() == 1);
    runtime.Stop();
}

TEST_CASE("runtime merges pending clipboard refreshes while preserving explicit callback count") {
    winclipboardx::RuntimeServices runtime(InMemoryRuntimeHooks());
    winclipboardx::RuntimeServicesOptions options;
    options.databasePath = L"unused";
    const auto window = reinterpret_cast<HWND>(0xFC11);
    options.clipboardMessageWindow = window;
    int captures = 0;
    int callbacks = 0;
    int refreshes = 0;
    options.clipboardCapture.readText = [&] {
        return std::optional<std::wstring>{L"synthetic " + std::to_wstring(++captures)};
    };
    options.onClipboardChanged = [&] { ++callbacks; };
    REQUIRE(runtime.Start(options));
    runtime.SetClipboardChangedObserver([&] { ++refreshes; });
    for (int index = 0; index < 5; ++index) {
        runtime.RouteClipboardWindowMessage(window, WM_CLIPBOARDUPDATE);
        runtime.Storage().WaitForIdle();
    }
    CHECK(callbacks == 0);
    CHECK(refreshes == 0);
    runtime.RouteClipboardWindowMessage(window, runtime.ClipboardCaptureCompletedMessage());
    CHECK(callbacks == 5);
    CHECK(refreshes == 1);
    runtime.RouteClipboardWindowMessage(window, runtime.ClipboardCaptureCompletedMessage());
    CHECK(refreshes == 1);
    runtime.Stop();
}

TEST_CASE("runtime coalesces clipboard storms into bounded capture work") {
    winclipboardx::RuntimeServices runtime(InMemoryRuntimeHooks());
    std::promise<void> entered;
    auto enteredFuture = entered.get_future();
    std::promise<void> release;
    auto releaseFuture = release.get_future().share();
    winclipboardx::RuntimeServicesOptions options;
    options.databasePath = L"unused";
    const auto window = reinterpret_cast<HWND>(0xFC12);
    options.clipboardMessageWindow = window;
    int captures = 0;
    int callbacks = 0;
    options.clipboardCapture.readText = [&] {
        if (++captures == 1) {
            entered.set_value();
            releaseFuture.wait();
        }
        return std::optional<std::wstring>{L"storm " + std::to_wstring(captures)};
    };
    options.onClipboardChanged = [&] { ++callbacks; };
    REQUIRE(runtime.Start(options));
    runtime.RouteClipboardWindowMessage(window, WM_CLIPBOARDUPDATE);
    const auto began = enteredFuture.wait_for(5s) == std::future_status::ready;
    if (!began) { release.set_value(); }
    REQUIRE(began);
    for (int index = 0; index < 100; ++index) {
        runtime.RouteClipboardWindowMessage(window, WM_CLIPBOARDUPDATE);
    }
    CHECK(runtime.Storage().Snapshot().queuedJobs == 0);
    release.set_value();
    runtime.Storage().WaitForIdle();
    CHECK(captures == 2);
    runtime.RouteClipboardWindowMessage(window, runtime.ClipboardCaptureCompletedMessage());
    CHECK(callbacks == 101);
    runtime.Stop();
}

TEST_CASE("storage worker bounds queued work without discarding accepted jobs") {
    winclipboardx::StorageWorker worker(2);
    std::promise<void> entered;
    auto enteredFuture = entered.get_future();
    std::promise<void> release;
    auto releaseFuture = release.get_future().share();
    int completed = 0;
    worker.Start();
    worker.Post([&] { entered.set_value(); releaseFuture.wait(); ++completed; });
    const auto began = enteredFuture.wait_for(5s) == std::future_status::ready;
    if (!began) { release.set_value(); }
    REQUIRE(began);
    CHECK(worker.TryPost([&] { ++completed; }));
    CHECK(worker.TryPost([&] { ++completed; }));
    CHECK_FALSE(worker.TryPost([&] { ++completed; }));
    CHECK_THROWS_AS(worker.Post([] {}), std::overflow_error);
    CHECK(worker.Snapshot().queuedJobs == 2);
    release.set_value();
    worker.WaitForIdle();
    worker.Stop();
    CHECK(completed == 3);
}

TEST_CASE("runtime default codec repairs missing legacy and original-path thumbnails in background") {
    RuntimePerformanceDirectory directory;
    const auto databasePath = directory.path / L"clipboard.db";
    auto database = winclipboardx::Database::OpenFile(databasePath.wstring());
    winclipboardx::HistoryRepository history(*database);
    const std::vector<std::wstring> originals{
        L"images/original/native.png", L"imports/quickclipboard/assets/legacy.png", L"old/original.png"};
    for (const auto& path : originals) { WritePng(directory.path / path); }
    history.InsertImage(originals[0], L"images/thumbs/native.png", L"image:native", false, 1);
    const auto imported = history.InsertImage(originals[1], L"", L"image:legacy", false, 2);
    history.InsertImage(originals[2], originals[2], L"image:old", false, 3);
    winclipboardx::FavoritesRepository favorites(*database);
    favorites.ToggleFromHistory(history, imported, 4);
    winclipboardx::RuntimeServices runtime;
    winclipboardx::RuntimeServicesOptions options;
    options.databasePath = databasePath.wstring();
    REQUIRE(runtime.StartWithDatabase(std::move(database), options));
    runtime.WaitForThumbnailBackfill();
    winclipboardx::HistoryRepository repaired(*runtime.DatabaseHandle());
    const auto page = repaired.ListPage(0, 10, L"");
    REQUIRE(page.size() == 3);
    for (const auto& item : page) {
        CHECK_FALSE(item.thumbRelPath.empty());
        CHECK(item.thumbRelPath != item.imageRelPath);
        CHECK(std::filesystem::file_size(directory.path / item.thumbRelPath) > 0);
        CHECK(std::filesystem::file_size(directory.path / item.imageRelPath) == kSmallPng.size());
    }
    winclipboardx::FavoritesRepository repairedFavorites(*runtime.DatabaseHandle());
    const auto favorite = repairedFavorites.GetById(L"history-" + std::to_wstring(imported));
    REQUIRE(favorite.has_value());
    CHECK_FALSE(favorite->thumbRelPath.empty());
    CHECK(std::filesystem::exists(directory.path / favorite->thumbRelPath));
    runtime.Stop();
}

TEST_CASE("native bitmap capture survives releasing clipboard-owned bitmap before encoding") {
    RuntimePerformanceDirectory directory;
    auto database = winclipboardx::Database::OpenInMemory();
    const unsigned int pixels[4]{0xFF112233, 0xFF223344, 0xFF334455, 0xFF445566};
    auto bitmap = ::CreateBitmap(2, 2, 1, 32, pixels);
    REQUIRE(bitmap != nullptr);
    bool closed = false;
    bool queuedAfterClose = false;
    winclipboardx::ClipboardCaptureOptions options;
    options.imageStoreRoot = directory.path.wstring();
    options.readText = [] { return std::optional<std::wstring>{}; };
    options.clipboardReadApi.openClipboard = [](HWND) { return true; };
    options.clipboardReadApi.isFormatAvailable = [](UINT format) { return format == CF_BITMAP; };
    options.clipboardReadApi.getClipboardData = [&](UINT) { return static_cast<HANDLE>(bitmap); };
    options.clipboardReadApi.closeClipboard = [&] {
        closed = true;
        ::DeleteObject(bitmap);
        bitmap = nullptr;
        return true;
    };
    options.queueThumbnailGeneration = [&](const auto&, const auto&, const auto&, int, int) {
        queuedAfterClose = closed;
    };
    winclipboardx::ClipboardCaptureService capture(*database, options);
    const auto result = capture.CaptureCurrent();
    CHECK(result.inserted);
    CHECK(closed);
    CHECK(queuedAfterClose);
}
