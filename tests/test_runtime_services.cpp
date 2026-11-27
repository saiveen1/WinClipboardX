#include <doctest/doctest.h>
#include "core/ContentFingerprint.h"

#include "app/RuntimeServices.h"
#include "storage/HistoryRepository.h"
#include "storage/DataMaintenance.h"
#include "storage/FavoritesRepository.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <future>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

namespace {

class ScopedTempDir {
public:
    ScopedTempDir() : path_(CreateUniquePath()) {}

    ~ScopedTempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
    }

    const std::filesystem::path& Path() const {
        return path_;
    }

private:
    static std::filesystem::path CreateUniquePath() {
        const auto base = std::filesystem::temp_directory_path() / "winclipboardx-tests" / "runtime-services";
        std::filesystem::create_directories(base);

        const auto seed = static_cast<unsigned long long>(
            std::chrono::steady_clock::now().time_since_epoch().count());

        for (unsigned long long attempt = 0; attempt < 256; ++attempt) {
            auto candidate = base / ("case-" + std::to_string(seed + attempt));
            if (std::filesystem::create_directory(candidate)) {
                return candidate;
            }
        }

        throw std::runtime_error("Failed to allocate a unique temporary directory for runtime service tests");
    }

    std::filesystem::path path_;
};

struct FakeClipboardReadApi {
    std::wstring text = L"";
    bool openResult = true;
    bool formatAvailable = true;
    HANDLE dataHandle = reinterpret_cast<HANDLE>(0xBEEF);
    int openCalls = 0;
    int closeCalls = 0;
    int formatChecks = 0;
    int getDataCalls = 0;
    int lockCalls = 0;
    int unlockCalls = 0;
    std::vector<UINT> requestedFormats;
    std::vector<HANDLE> unlockedHandles;

    winclipboardx::ClipboardReadApiHooks MakeHooks() {
        winclipboardx::ClipboardReadApiHooks hooks;
        hooks.openClipboard = [this](HWND) {
            ++openCalls;
            return openResult;
        };
        hooks.closeClipboard = [this]() {
            ++closeCalls;
            return true;
        };
        hooks.isFormatAvailable = [this](UINT format) {
            ++formatChecks;
            requestedFormats.push_back(format);
            return formatAvailable;
        };
        hooks.getClipboardData = [this](UINT format) {
            ++getDataCalls;
            requestedFormats.push_back(format);
            return dataHandle;
        };
        hooks.clipboardDataSize = [this](HANDLE) { return (text.size() + 1) * sizeof(wchar_t); };
        hooks.lockClipboardData = [this](HANDLE handle) {
            ++lockCalls;
            requestedFormats.push_back(handle == dataHandle ? CF_UNICODETEXT : 0U);
            return text.c_str();
        };
        hooks.unlockClipboardData = [this](HANDLE handle) {
            ++unlockCalls;
            unlockedHandles.push_back(handle);
        };
        return hooks;
    }
};

using BinaryBuffer = winclipboardx::ClipboardBinaryBuffer;

BinaryBuffer ReadBinaryFile(const std::filesystem::path& path) {
    std::ifstream stream(path, std::ios::binary);
    return BinaryBuffer(
        std::istreambuf_iterator<char>(stream),
        std::istreambuf_iterator<char>());
}

std::wstring HexFingerprint(const BinaryBuffer& bytes) {
    unsigned long long value = 1469598103934665603ull;
    for (const auto byte : bytes) {
        value ^= static_cast<unsigned long long>(byte);
        value *= 1099511628211ull;
    }

    wchar_t buffer[17] = {};
    swprintf_s(buffer, L"%016llx", value);
    return std::wstring(buffer);
}

struct FakeClipboardImageCapture {
    BinaryBuffer pngBytes{0x89, 0x50, 0x4e, 0x47, 0x41, 0x42};
    BinaryBuffer thumbBytes{0x89, 0x50, 0x4e, 0x47, 0x11};
    HANDLE bitmapHandle = reinterpret_cast<HANDLE>(0xCC01);
    int encodeCalls = 0;
    int thumbnailCalls = 0;
    BinaryBuffer thumbnailInput;
    int thumbnailWidth = 0;
    int thumbnailHeight = 0;

    winclipboardx::ClipboardImageCodecApiHooks MakeHooks() {
        winclipboardx::ClipboardImageCodecApiHooks hooks;
        hooks.encodeBitmapToPng = [this](HANDLE handle) -> std::optional<BinaryBuffer> {
            ++encodeCalls;
            if (handle != bitmapHandle) {
                return std::nullopt;
            }

            return pngBytes;
        };
        hooks.createThumbnailPng = [this](const BinaryBuffer& source, int maxWidth, int maxHeight)
            -> std::optional<BinaryBuffer> {
            ++thumbnailCalls;
            thumbnailInput = source;
            thumbnailWidth = maxWidth;
            thumbnailHeight = maxHeight;
            return thumbBytes;
        };
        return hooks;
    }
};

}  // namespace

TEST_CASE("runtime services start storage and thumbnail workers while keeping clipboard watcher headless by default") {
    ScopedTempDir tempDir;

    winclipboardx::RuntimeServices services;
    winclipboardx::RuntimeServicesOptions options;
    options.databasePath = (tempDir.Path() / "data" / "clipboard.db").wstring();

    REQUIRE(services.Start(options));
    CHECK(services.IsStarted() == true);
    CHECK(services.DatabaseHandle() != nullptr);
    CHECK(services.Storage().Snapshot().running == true);
    CHECK(services.Thumbnails().IsRunning() == true);
    CHECK(services.Clipboard().IsRunning() == false);

    services.Stop();

    CHECK(services.IsStarted() == false);
    CHECK(services.DatabaseHandle() == nullptr);
    CHECK(services.Storage().Snapshot().running == false);
    CHECK(services.Thumbnails().IsRunning() == false);
    CHECK(services.Clipboard().IsRunning() == false);
}

TEST_CASE("runtime services keep separate foreground and capture database handles") {
    ScopedTempDir tempDir;

    winclipboardx::RuntimeServices services;
    winclipboardx::RuntimeServicesOptions options;
    options.databasePath = (tempDir.Path() / "data" / "clipboard.db").wstring();

    REQUIRE(services.Start(options));
    REQUIRE(services.DatabaseHandle() != nullptr);
    REQUIRE(services.CaptureDatabaseHandle() != nullptr);
    CHECK(services.DatabaseHandle() != services.CaptureDatabaseHandle());
    CHECK(services.DatabaseHandle()->ConnectionLocation() == services.CaptureDatabaseHandle()->ConnectionLocation());

    services.Stop();
}

TEST_CASE("runtime services adopt a pre-opened database without reopening it by path") {
    int openDatabaseCalls = 0;

    winclipboardx::RuntimeServicesHooks hooks;
    hooks.openDatabase = [&openDatabaseCalls](const std::wstring&) {
        ++openDatabaseCalls;
        return winclipboardx::Database::OpenInMemory();
    };

    auto database = winclipboardx::Database::OpenInMemory();
    REQUIRE(database != nullptr);

    winclipboardx::HistoryRepository seededHistory(*database);
    seededHistory.InsertText(L"alpha", L"alpha", false, 100);

    winclipboardx::RuntimeServices services(hooks);
    winclipboardx::RuntimeServicesOptions options;
    options.databasePath = L"ignored.db";

    REQUIRE(services.StartWithDatabase(std::move(database), options) == true);
    CHECK(openDatabaseCalls == 0);
    REQUIRE(services.DatabaseHandle() != nullptr);

    winclipboardx::HistoryRepository history(*services.DatabaseHandle());
    const auto page = history.ListPage(0, 10, L"");
    REQUIRE(page.size() == 1);
    CHECK(page[0].textContent == L"alpha");

    services.Stop();
}

TEST_CASE("runtime services allow injected database and clipboard startup hooks for headless integration tests") {
    std::vector<std::wstring> openedPaths;
    int notifications = 0;

    winclipboardx::RuntimeServicesHooks hooks;
    hooks.openDatabase = [&openedPaths](const std::wstring& databasePath) {
        openedPaths.push_back(databasePath);
        return winclipboardx::Database::OpenInMemory();
    };
    hooks.startClipboardWatcher = [](winclipboardx::ClipboardWatcher& watcher,
                                     winclipboardx::ClipboardWatcher::Callback onClipboardChanged) {
        watcher.Start(std::move(onClipboardChanged));
    };

    winclipboardx::RuntimeServices services(hooks);
    winclipboardx::RuntimeServicesOptions options;
    options.databasePath = L"ignored.db";
    options.onClipboardChanged = [&notifications] { ++notifications; };

    REQUIRE(services.Start(options));
    CHECK(openedPaths == std::vector<std::wstring>{L"ignored.db"});
    CHECK(services.Clipboard().IsRunning() == true);
    CHECK(services.Clipboard().UsesMessageWindow() == false);

    services.Clipboard().NotifyClipboardChanged();
    CHECK(notifications == 1);
}

TEST_CASE("runtime services reject null database handles and unwind startup before watcher hooks run") {
    bool clipboardStartAttempted = false;

    winclipboardx::RuntimeServicesHooks hooks;
    hooks.openDatabase = [](const std::wstring&) {
        return std::unique_ptr<winclipboardx::Database>{};
    };
    hooks.startClipboardWatcher = [&clipboardStartAttempted](winclipboardx::ClipboardWatcher& watcher,
                                                             winclipboardx::ClipboardWatcher::Callback onClipboardChanged) {
        clipboardStartAttempted = true;
        watcher.Start(std::move(onClipboardChanged));
    };

    winclipboardx::RuntimeServices services(hooks);
    winclipboardx::RuntimeServicesOptions options;
    options.databasePath = L"ignored.db";
    options.onClipboardChanged = [] {};

    CHECK(services.Start(options) == false);
    CHECK(services.IsStarted() == false);
    CHECK(services.DatabaseHandle() == nullptr);
    CHECK(services.Storage().Snapshot().running == false);
    CHECK(services.Thumbnails().IsRunning() == false);
    CHECK(services.Clipboard().IsRunning() == false);
    CHECK(clipboardStartAttempted == false);
}

TEST_CASE("runtime services ingest provided clipboard text through the default headless watcher path") {
    int notifications = 0;
    std::vector<std::optional<std::wstring>> providedTexts{
        std::optional<std::wstring>(L"Alpha"),
        std::optional<std::wstring>(L"ALPHA"),
    };
    std::vector<long long> timestamps{100, 200};
    std::size_t textIndex = 0;
    std::size_t timestampIndex = 0;

    winclipboardx::RuntimeServicesHooks hooks;
    hooks.openDatabase = [](const std::wstring&) {
        return winclipboardx::Database::OpenInMemory();
    };
    hooks.startClipboardWatcher = [](winclipboardx::ClipboardWatcher& watcher,
                                     winclipboardx::ClipboardWatcher::Callback onClipboardChanged) {
        watcher.Start(std::move(onClipboardChanged));
    };

    winclipboardx::RuntimeServices services(hooks);
    winclipboardx::RuntimeServicesOptions options;
    options.databasePath = L"ignored.db";
    options.onClipboardChanged = [&notifications] { ++notifications; };
    options.clipboardCapture.readText = [&]() { return providedTexts.at(textIndex++); };
    options.clipboardCapture.now = [&]() { return timestamps.at(timestampIndex++); };

    REQUIRE(services.Start(options));
    CHECK(services.Clipboard().IsRunning() == true);
    CHECK(services.Clipboard().UsesMessageWindow() == false);

    services.Clipboard().NotifyClipboardChanged();
    services.Clipboard().NotifyClipboardChanged();

    CHECK(notifications == 2);

    winclipboardx::HistoryRepository history(*services.DatabaseHandle());
    const auto page = history.ListPage(0, 10, L"");
    REQUIRE(page.size() == 2);
    CHECK(page[0].textContent == L"ALPHA");
    CHECK(page[0].dedupKey == winclipboardx::ContentFingerprint::ForText(page[0].textContent));
    CHECK(page[0].createdAt == 200);
    CHECK(page[0].updatedAt == 200);

    services.Stop();
}

TEST_CASE("runtime services ingest unicode clipboard text through default clipboard api hooks when no provider is injected") {
    FakeClipboardReadApi clipboard;
    clipboard.text = L"默认 剪贴板";

    winclipboardx::RuntimeServicesHooks hooks;
    hooks.openDatabase = [](const std::wstring&) {
        return winclipboardx::Database::OpenInMemory();
    };
    hooks.startClipboardWatcher = [](winclipboardx::ClipboardWatcher& watcher,
                                     winclipboardx::ClipboardWatcher::Callback onClipboardChanged) {
        watcher.Start(std::move(onClipboardChanged));
    };

    winclipboardx::RuntimeServices services(hooks);
    winclipboardx::RuntimeServicesOptions options;
    options.databasePath = L"ignored.db";
    options.clipboardCapture.now = []() { return 456LL; };
    options.clipboardCapture.clipboardReadApi = clipboard.MakeHooks();
    REQUIRE(static_cast<bool>(options.clipboardCapture.clipboardReadApi.openClipboard) == true);
    REQUIRE(static_cast<bool>(options.clipboardCapture.clipboardReadApi.isFormatAvailable) == true);
    REQUIRE(static_cast<bool>(options.clipboardCapture.clipboardReadApi.getClipboardData) == true);
    REQUIRE(static_cast<bool>(options.clipboardCapture.clipboardReadApi.lockClipboardData) == true);
    REQUIRE(static_cast<bool>(options.clipboardCapture.clipboardReadApi.unlockClipboardData) == true);

    REQUIRE(services.Start(options));
    CHECK(services.Clipboard().IsRunning() == true);
    CHECK(services.Clipboard().UsesMessageWindow() == false);

    services.Clipboard().NotifyClipboardChanged();

    CHECK(clipboard.openCalls == 1);
    CHECK(clipboard.closeCalls == 1);
    CHECK(clipboard.formatChecks == 1);
    CHECK(clipboard.getDataCalls == 1);
    CHECK(clipboard.lockCalls == 1);
    CHECK(clipboard.unlockCalls == 1);
    CHECK(clipboard.requestedFormats == std::vector<UINT>{CF_UNICODETEXT, CF_UNICODETEXT, CF_UNICODETEXT});
    CHECK(clipboard.unlockedHandles == std::vector<HANDLE>{clipboard.dataHandle});

    winclipboardx::HistoryRepository history(*services.DatabaseHandle());
    const auto page = history.ListPage(0, 10, L"");
    REQUIRE(page.size() == 1);
    CHECK(page[0].textContent == L"默认 剪贴板");
    CHECK(page[0].dedupKey == winclipboardx::ContentFingerprint::ForText(page[0].textContent));
    CHECK(page[0].createdAt == 456);
    CHECK(page[0].updatedAt == 456);

    services.Stop();
}

TEST_CASE("runtime services capture text and image providers together through the default headless watcher path") {
    int notifications = 0;
    std::vector<std::optional<std::wstring>> providedTexts{
        std::optional<std::wstring>(L"Alpha"),
        std::nullopt,
    };
    std::vector<std::optional<winclipboardx::ClipboardImageContent>> providedImages{
        winclipboardx::ClipboardImageContent{
            L"captures/runtime-image.png",
            L"captures/runtime-image-thumb.png",
            L"image:captures/runtime-image.png",
        },
    };
    std::vector<long long> timestamps{100, 200};
    std::size_t textIndex = 0;
    std::size_t imageIndex = 0;
    std::size_t timestampIndex = 0;

    winclipboardx::RuntimeServicesHooks hooks;
    hooks.openDatabase = [](const std::wstring&) {
        return winclipboardx::Database::OpenInMemory();
    };
    hooks.startClipboardWatcher = [](winclipboardx::ClipboardWatcher& watcher,
                                     winclipboardx::ClipboardWatcher::Callback onClipboardChanged) {
        watcher.Start(std::move(onClipboardChanged));
    };

    winclipboardx::RuntimeServices services(hooks);
    winclipboardx::RuntimeServicesOptions options;
    options.databasePath = L"ignored.db";
    options.onClipboardChanged = [&notifications] { ++notifications; };
    options.clipboardCapture.readText = [&]() { return providedTexts.at(textIndex++); };
    options.clipboardCapture.readImage = [&]() { return providedImages.at(imageIndex++); };
    options.clipboardCapture.now = [&]() { return timestamps.at(timestampIndex++); };

    REQUIRE(services.Start(options));
    CHECK(services.Clipboard().IsRunning() == true);
    CHECK(services.Clipboard().UsesMessageWindow() == false);

    services.Clipboard().NotifyClipboardChanged();
    services.Clipboard().NotifyClipboardChanged();

    CHECK(notifications == 2);

    winclipboardx::HistoryRepository history(*services.DatabaseHandle());
    const auto page = history.ListPage(0, 10, L"");
    REQUIRE(page.size() == 2);
    CHECK(page[0].kind == winclipboardx::ItemKind::Image);
    CHECK(page[0].imageRelPath == L"captures/runtime-image.png");
    CHECK(page[0].thumbRelPath == L"captures/runtime-image-thumb.png");
    CHECK(page[0].dedupKey == L"image:captures/runtime-image.png");
    CHECK(page[0].createdAt == 200);
    CHECK(page[1].kind == winclipboardx::ItemKind::Text);
    CHECK(page[1].textContent == L"Alpha");
    CHECK(page[1].dedupKey == winclipboardx::ContentFingerprint::ForText(page[1].textContent));
    CHECK(page[1].createdAt == 100);

    services.Stop();
}

TEST_CASE("runtime services notify clipboard observers registered after startup") {
    winclipboardx::RuntimeServicesHooks hooks;
    hooks.openDatabase = [](const std::wstring&) {
        return winclipboardx::Database::OpenInMemory();
    };
    hooks.startClipboardWatcher = [](winclipboardx::ClipboardWatcher& watcher,
                                     winclipboardx::ClipboardWatcher::Callback onClipboardChanged) {
        watcher.Start(std::move(onClipboardChanged));
    };

    winclipboardx::RuntimeServices services(hooks);
    winclipboardx::RuntimeServicesOptions options;
    options.databasePath = L"ignored.db";
    options.onClipboardChanged = [] {};

    int notifications = 0;

    REQUIRE(services.Start(options));

    services.SetClipboardChangedObserver([&notifications] {
        ++notifications;
    });

    services.Clipboard().NotifyClipboardChanged();

    CHECK(notifications == 1);

    services.Stop();
}

TEST_CASE("runtime services derive the image store root from the database path for default clipboard image capture") {
    ScopedTempDir tempDir;
    FakeClipboardImageCapture imageCapture;
    int notifications = 0;

    winclipboardx::RuntimeServicesHooks hooks;
    hooks.startClipboardWatcher = [](winclipboardx::ClipboardWatcher& watcher,
                                     winclipboardx::ClipboardWatcher::Callback onClipboardChanged) {
        watcher.Start(std::move(onClipboardChanged));
    };

    winclipboardx::RuntimeServices services(hooks);
    winclipboardx::RuntimeServicesOptions options;
    options.databasePath = (tempDir.Path() / "store" / "WinClipboardX.db").wstring();
    options.onClipboardChanged = [&notifications] { ++notifications; };
    options.clipboardCapture.now = []() { return 900LL; };
    options.clipboardCapture.imageThumbnailMaxWidth = 128;
    options.clipboardCapture.imageThumbnailMaxHeight = 72;
    options.clipboardCapture.clipboardReadApi.openClipboard = [](HWND) { return true; };
    options.clipboardCapture.clipboardReadApi.closeClipboard = []() { return true; };
    options.clipboardCapture.clipboardReadApi.isFormatAvailable = [](UINT format) { return format == CF_BITMAP; };
    options.clipboardCapture.clipboardReadApi.getClipboardData =
        [&imageCapture](UINT format) { return format == CF_BITMAP ? imageCapture.bitmapHandle : nullptr; };
    options.clipboardCapture.clipboardImageCodec = imageCapture.MakeHooks();

    REQUIRE(services.Start(options));
    REQUIRE(services.DatabaseHandle() != nullptr);

    services.Clipboard().NotifyClipboardChanged();
    services.Storage().WaitForIdle();
    services.Thumbnails().WaitForIdle();

    CHECK(notifications == 1);
    CHECK(imageCapture.encodeCalls == 1);
    CHECK(imageCapture.thumbnailCalls == 1);
    CHECK(imageCapture.thumbnailInput == imageCapture.pngBytes);
    CHECK(imageCapture.thumbnailWidth == 128);
    CHECK(imageCapture.thumbnailHeight == 72);

    const auto fingerprint = HexFingerprint(imageCapture.pngBytes);
    const auto expectedImageRelPath =
        (std::filesystem::path(L"images") / L"original" / (fingerprint + L".png")).wstring();
    const auto expectedThumbRelPath =
        (std::filesystem::path(L"images") / L"thumbs" / (fingerprint + L".png")).wstring();

    winclipboardx::HistoryRepository history(*services.DatabaseHandle());
    const auto page = history.ListPage(0, 10, L"");
    REQUIRE(page.size() == 1);
    CHECK(page[0].kind == winclipboardx::ItemKind::Image);
    CHECK(page[0].imageRelPath == expectedImageRelPath);
    CHECK(page[0].thumbRelPath == expectedThumbRelPath);
    CHECK(page[0].dedupKey == L"image:" + fingerprint);
    CHECK(page[0].createdAt == 900);
    CHECK(page[0].updatedAt == 900);

    const auto expectedStoreRoot = tempDir.Path() / "store";
    CHECK(ReadBinaryFile(expectedStoreRoot / page[0].imageRelPath) == imageCapture.pngBytes);
    CHECK(ReadBinaryFile(expectedStoreRoot / page[0].thumbRelPath) == imageCapture.thumbBytes);

    services.Stop();
}

TEST_CASE("runtime services queue thumbnail generation onto the thumbnail worker instead of capture") {
    ScopedTempDir tempDir;
    FakeClipboardImageCapture imageCapture;
    std::vector<winclipboardx::ThumbnailRequest> thumbnailRequests;

    winclipboardx::RuntimeServicesHooks hooks;
    hooks.startClipboardWatcher = [](winclipboardx::ClipboardWatcher& watcher,
                                     winclipboardx::ClipboardWatcher::Callback onClipboardChanged) {
        watcher.Start(std::move(onClipboardChanged));
    };

    winclipboardx::RuntimeServices services(hooks);
    winclipboardx::RuntimeServicesOptions options;
    options.databasePath = (tempDir.Path() / "store" / "WinClipboardX.db").wstring();
    options.clipboardCapture.now = []() { return 901LL; };
    options.clipboardCapture.imageThumbnailMaxWidth = 144;
    options.clipboardCapture.imageThumbnailMaxHeight = 96;
    options.clipboardCapture.clipboardReadApi.openClipboard = [](HWND) { return true; };
    options.clipboardCapture.clipboardReadApi.closeClipboard = []() { return true; };
    options.clipboardCapture.clipboardReadApi.isFormatAvailable = [](UINT format) { return format == CF_BITMAP; };
    options.clipboardCapture.clipboardReadApi.getClipboardData =
        [&imageCapture](UINT format) { return format == CF_BITMAP ? imageCapture.bitmapHandle : nullptr; };
    options.clipboardCapture.clipboardImageCodec = imageCapture.MakeHooks();
    options.thumbnailGenerateHandler =
        [&thumbnailRequests](const winclipboardx::ThumbnailRequest& request) {
            thumbnailRequests.push_back(request);
            return std::optional<BinaryBuffer>{};
        };

    REQUIRE(services.Start(options));
    services.Clipboard().NotifyClipboardChanged();
    services.Storage().WaitForIdle();
    services.Thumbnails().WaitForIdle();

    const auto fingerprint = HexFingerprint(imageCapture.pngBytes);
    const auto expectedStoreRoot = tempDir.Path() / "store";
    const auto expectedImageRelPath =
        (std::filesystem::path(L"images") / L"original" / (fingerprint + L".png")).wstring();
    const auto expectedThumbRelPath =
        (std::filesystem::path(L"images") / L"thumbs" / (fingerprint + L".png")).wstring();

    CHECK(imageCapture.encodeCalls == 1);
    CHECK(imageCapture.thumbnailCalls == 0);
    REQUIRE(thumbnailRequests.size() == 1);
    CHECK(thumbnailRequests[0].originalAbsPath == (expectedStoreRoot / expectedImageRelPath).wstring());
    CHECK(thumbnailRequests[0].thumbAbsPath == (expectedStoreRoot / expectedThumbRelPath).wstring());
    CHECK(thumbnailRequests[0].sourcePng == imageCapture.pngBytes);
    CHECK(thumbnailRequests[0].maxWidth == 144);
    CHECK(thumbnailRequests[0].maxHeight == 96);

    winclipboardx::HistoryRepository history(*services.DatabaseHandle());
    const auto page = history.ListPage(0, 10, L"");
    REQUIRE(page.size() == 1);
    CHECK(page[0].thumbRelPath == expectedThumbRelPath);

    services.Stop();
}

TEST_CASE("px1593 capture and authorized cleanup complete during thumbnail decode") {
    using namespace winclipboardx;
    using namespace std::chrono_literals;
    bool backfill = false;
    SUBCASE("new capture") {}
    SUBCASE("startup backfill") { backfill = true; }
    enum class Owner { ClearOnly, ClearedAndCleaned, Favorite, AlreadyPublished };
    for (const auto owner : {Owner::ClearOnly, Owner::ClearedAndCleaned, Owner::Favorite, Owner::AlreadyPublished}) {
        const bool keepFavorite = owner == Owner::Favorite || owner == Owner::AlreadyPublished;
        ScopedTempDir directory;
        FakeClipboardImageCapture image;
        const auto original = std::filesystem::path(L"images") / L"original" / (HexFingerprint(image.pngBytes) + L".png");
        const auto thumb = ThumbnailWorker::CachePathForImage(original.wstring());
        const auto target = directory.Path() / thumb;
        const auto dbPath = directory.Path() / L"fixture.db";
        auto db = backfill ? Database::OpenFile(dbPath.wstring()) : Database::OpenInMemory();
        if (backfill) {
            std::filesystem::create_directories((directory.Path() / original).parent_path());
            std::ofstream file(directory.Path() / original, std::ios::binary);
            file.write(reinterpret_cast<const char*>(image.pngBytes.data()), image.pngBytes.size());
            HistoryRepository(*db).InsertImage(original.wstring(), original.wstring(), L"image:fixture", false, 1);
        }
        std::promise<void> entered, release;
        auto started = entered.get_future();
        auto released = release.get_future();
        std::atomic<bool> first{true}, copyText{false};
        RuntimeServices runtime;
        RuntimeServicesOptions options;
        options.databasePath = dbPath.wstring();
        options.backfillWithInjectedRenderer = backfill;
        options.clipboardMessageWindow = reinterpret_cast<HWND>(0x8162);
        runtime.Clipboard().SetMessageWindowHooks({[](HWND) { return true; }, [](HWND) {}});
        options.clipboardCapture.readText = [&] { return copyText ? std::optional<std::wstring>{L"during decode"} : std::nullopt; };
        options.clipboardCapture.clipboardReadApi.openClipboard = [](HWND) { return true; };
        options.clipboardCapture.clipboardReadApi.closeClipboard = [] { return true; };
        options.clipboardCapture.clipboardReadApi.isFormatAvailable = [](UINT format) { return format == CF_BITMAP; };
        options.clipboardCapture.clipboardReadApi.getClipboardData = [&](UINT) { return image.bitmapHandle; };
        options.clipboardCapture.clipboardImageCodec = image.MakeHooks();
        options.clipboardCapture.clipboardImageCodec.createThumbnailPng = [&](const BinaryBuffer& source, int, int) {
            if (first.exchange(false)) { entered.set_value(); released.wait(); }
            return source == image.pngBytes ? std::optional<BinaryBuffer>{image.thumbBytes} : std::nullopt;
        };
        REQUIRE(runtime.StartWithDatabase(std::move(db), options));
        auto notify = [&] { runtime.RouteClipboardWindowMessage(options.clipboardMessageWindow, WM_CLIPBOARDUPDATE); };
        if (!backfill) notify();
        const bool decoding = started.wait_for(3s) == std::future_status::ready;
        if (!decoding) release.set_value();
        REQUIRE(decoding);
        auto concurrent = std::async(std::launch::async, [&] {
            copyText = true;
            notify();
            runtime.Storage().WaitForIdle();
            bool success = false;
            runtime.RunDataMaintenance([&] {
                auto& connection = *runtime.DatabaseHandle();
                HistoryRepository history(connection);
                const auto rows = history.ListPage(0, 10, L"");
                if (rows.size() != 2) return;
                for (const auto& row : rows) {
                    if (row.kind == ItemKind::Image && keepFavorite)
                        FavoritesRepository(connection).ToggleFromHistory(history, row.id, 2);
                }
                DataMaintenanceService maintenance(connection, directory.Path().wstring());
                const auto clear = maintenance.ClearHistory(HistoryClearScope::ImagesOnly);
                success = clear.success && clear.deletedRows == 1 &&
                    (owner == Owner::ClearOnly || maintenance.CleanupImageArtifacts().success);
                if (owner == Owner::AlreadyPublished) {
                    std::filesystem::create_directories(target.parent_path());
                    std::ofstream(target, std::ios::binary).put('X');
                }
            });
            return success;
        });
        const bool completedDuringDecode = concurrent.wait_for(3s) == std::future_status::ready;
        release.set_value();
        CHECK(completedDuringDecode);
        REQUIRE(concurrent.get());
        runtime.Thumbnails().WaitForIdle();
        runtime.WaitForThumbnailBackfill();
        const auto rows = HistoryRepository(*runtime.DatabaseHandle()).ListPage(0, 10, L"");
        REQUIRE(rows.size() == 1);
        CHECK(rows.front().textContent == L"during decode");
        if (!keepFavorite) {
            CHECK_FALSE(std::filesystem::exists(target));
            CHECK(std::filesystem::exists(directory.Path() / original) == (owner == Owner::ClearOnly));
        } else {
            CHECK(ReadBinaryFile(directory.Path() / original) == image.pngBytes);
            CHECK(ReadBinaryFile(target) == (owner == Owner::AlreadyPublished ? BinaryBuffer{'X'} : image.thumbBytes));
            const auto favorites = FavoritesRepository(*runtime.DatabaseHandle()).SearchPage(0, 10, L"");
            REQUIRE(favorites.size() == 1);
            CHECK(favorites.front().thumbRelPath == thumb);
        }
    }
}
