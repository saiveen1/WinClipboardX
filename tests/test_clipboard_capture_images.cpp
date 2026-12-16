#include <doctest/doctest.h>

#include "app/ClipboardCaptureService.h"
#include "storage/Database.h"
#include "storage/FavoritesRepository.h"
#include "storage/HistoryRepository.h"

#include <filesystem>
#include <fstream>
#include <algorithm>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <system_error>
#include <type_traits>
#include <vector>

#include <propidl.h>
#include <gdiplus.h>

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

using BinaryBuffer = winclipboardx::ClipboardBinaryBuffer;

BinaryBuffer ReadBinaryFile(const std::filesystem::path& path) {
    std::ifstream stream(path, std::ios::binary);
    return BinaryBuffer(
        std::istreambuf_iterator<char>(stream),
        std::istreambuf_iterator<char>());
}

HGLOBAL CreateClipboardDibHandle(const int width, const int height, const unsigned int pixelBgra) {
    const auto pixelBytes = static_cast<SIZE_T>(width * height * 4);
    const auto totalBytes = sizeof(BITMAPINFOHEADER) + pixelBytes;
    const auto handle = ::GlobalAlloc(GMEM_MOVEABLE, totalBytes);
    if (handle == nullptr) {
        return nullptr;
    }

    auto* bytes = static_cast<unsigned char*>(::GlobalLock(handle));
    if (bytes == nullptr) {
        ::GlobalFree(handle);
        return nullptr;
    }

    BITMAPINFOHEADER header{};
    header.biSize = sizeof(BITMAPINFOHEADER);
    header.biWidth = width;
    header.biHeight = height;
    header.biPlanes = 1;
    header.biBitCount = 32;
    header.biCompression = BI_RGB;
    header.biSizeImage = static_cast<DWORD>(pixelBytes);
    std::memcpy(bytes, &header, sizeof(header));
    auto* pixels = reinterpret_cast<unsigned int*>(bytes + sizeof(BITMAPINFOHEADER));
    for (SIZE_T index = 0; index < static_cast<SIZE_T>(width * height); ++index) {
        pixels[index] = pixelBgra;
    }

    (void)::GlobalUnlock(handle);
    return handle;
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
    BinaryBuffer pngBytes{0x89, 0x50, 0x4e, 0x47, 0x10, 0x20, 0x30};
    BinaryBuffer thumbBytes{0x89, 0x50, 0x4e, 0x47, 0xaa, 0xbb};
    HANDLE bitmapHandle = reinterpret_cast<HANDLE>(0x7701);
    int openCalls = 0;
    int closeCalls = 0;
    int formatChecks = 0;
    int getClipboardDataCalls = 0;
    int encodeCalls = 0;
    int thumbnailCalls = 0;
    std::vector<UINT> requestedFormats;
    BinaryBuffer thumbInput;
    int thumbWidth = 0;
    int thumbHeight = 0;

    winclipboardx::ClipboardReadApiHooks MakeReadHooks() {
        winclipboardx::ClipboardReadApiHooks hooks;
        hooks.openClipboard = [this](HWND) {
            ++openCalls;
            return true;
        };
        hooks.closeClipboard = [this]() {
            ++closeCalls;
            return true;
        };
        hooks.isFormatAvailable = [this](UINT format) {
            ++formatChecks;
            requestedFormats.push_back(format);
            return format == CF_BITMAP;
        };
        hooks.getClipboardData = [this](UINT format) {
            ++getClipboardDataCalls;
            requestedFormats.push_back(format);
            return format == CF_BITMAP ? bitmapHandle : nullptr;
        };
        return hooks;
    }

    winclipboardx::ClipboardImageCodecApiHooks MakeCodecHooks() {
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
            thumbInput = source;
            thumbWidth = maxWidth;
            thumbHeight = maxHeight;
            return thumbBytes;
        };
        return hooks;
    }
};

}  // namespace

TEST_CASE("history repository stores image rows and favorites keep image metadata when toggled from history") {
    auto db = winclipboardx::Database::OpenInMemory();
    winclipboardx::HistoryRepository history(*db);
    winclipboardx::FavoritesRepository favorites(*db);

    const auto historyId = history.InsertImage(
        L"images/cat.png",
        L"thumbs/cat.png",
        L"image:images/cat.png",
        false,
        123);

    const auto historyPage = history.ListPage(0, 10, L"");
    REQUIRE(historyPage.size() == 1);
    CHECK(historyPage[0].kind == winclipboardx::ItemKind::Image);
    CHECK(historyPage[0].textContent.empty());
    CHECK(historyPage[0].imageRelPath == L"images/cat.png");
    CHECK(historyPage[0].thumbRelPath == L"thumbs/cat.png");
    CHECK(historyPage[0].dedupKey == L"image:images/cat.png");

    favorites.ToggleFromHistory(history, historyId, 456);
    favorites.UpdateTitleAndNote(L"history-" + std::to_wstring(historyId), L"Cat snapshot", L"Sticker");

    const auto storedFavorite = favorites.GetById(L"history-" + std::to_wstring(historyId));
    REQUIRE(storedFavorite.has_value());
    CHECK(storedFavorite->kind == winclipboardx::ItemKind::Image);
    CHECK(storedFavorite->title == L"Cat snapshot");
    CHECK(storedFavorite->note == L"Sticker");
    CHECK(storedFavorite->textContent.empty());
    CHECK(storedFavorite->imageRelPath == L"images/cat.png");
    CHECK(storedFavorite->thumbRelPath == L"thumbs/cat.png");

    const auto searchPage = favorites.SearchPage(0, 10, L"sticker");
    REQUIRE(searchPage.size() == 1);
    CHECK(searchPage[0].id == L"history-" + std::to_wstring(historyId));
    CHECK(searchPage[0].kind == winclipboardx::ItemKind::Image);
}

TEST_CASE("clipboard capture service ingests provided image metadata when text capture has nothing to store") {
    auto db = winclipboardx::Database::OpenInMemory();
    std::vector<std::optional<std::wstring>> providedTexts{std::nullopt};
    std::vector<std::optional<winclipboardx::ClipboardImageContent>> providedImages{
        winclipboardx::ClipboardImageContent{
            L"captures/image-01.png",
            L"captures/thumb-01.png",
            L"image:captures/image-01.png",
        },
    };
    std::vector<long long> timestamps{789};
    std::size_t textIndex = 0;
    std::size_t imageIndex = 0;
    std::size_t timestampIndex = 0;

    winclipboardx::ClipboardCaptureOptions options;
    options.readText = [&]() { return providedTexts.at(textIndex++); };
    options.readImage = [&]() { return providedImages.at(imageIndex++); };
    options.now = [&]() { return timestamps.at(timestampIndex++); };

    winclipboardx::ClipboardCaptureService service(*db, options);

    const auto result = service.CaptureCurrent();

    CHECK(result.inserted == true);
    CHECK(result.replacedRecentDuplicate == false);
    CHECK(result.historyId > 0);

    winclipboardx::HistoryRepository history(*db);
    const auto page = history.ListPage(0, 10, L"");
    REQUIRE(page.size() == 1);
    CHECK(page[0].kind == winclipboardx::ItemKind::Image);
    CHECK(page[0].textContent.empty());
    CHECK(page[0].imageRelPath == L"captures/image-01.png");
    CHECK(page[0].thumbRelPath == L"captures/thumb-01.png");
    CHECK(page[0].dedupKey == L"image:captures/image-01.png");
    CHECK(page[0].createdAt == 789);
    CHECK(page[0].updatedAt == 789);
}

TEST_CASE("clipboard capture service default image path persists deterministic image assets under the store root") {
    ScopedTempDir tempDir(L"capture-images-default");
    FakeClipboardImageCapture clipboard;
    auto db = winclipboardx::Database::OpenInMemory();

    winclipboardx::ClipboardCaptureOptions options;
    options.readText = []() { return std::optional<std::wstring>{}; };
    options.now = []() { return 777LL; };
    options.imageStoreRoot = tempDir.Path().wstring();
    options.clipboardReadApi = clipboard.MakeReadHooks();
    options.clipboardImageCodec = clipboard.MakeCodecHooks();
    options.imageThumbnailMaxWidth = 160;
    options.imageThumbnailMaxHeight = 90;

    winclipboardx::ClipboardCaptureService service(*db, options);

    const auto result = service.CaptureCurrent();

    const auto expectedFingerprint = HexFingerprint(clipboard.pngBytes);
    const auto expectedImageRelPath =
        (std::filesystem::path(L"images") / L"original" / (expectedFingerprint + L".png")).wstring();
    const auto expectedThumbRelPath =
        (std::filesystem::path(L"images") / L"thumbs" / (expectedFingerprint + L".png")).wstring();

    CHECK(result.inserted == true);
    CHECK(result.replacedRecentDuplicate == false);
    CHECK(result.historyId > 0);
    CHECK(clipboard.openCalls == 1);
    CHECK(clipboard.closeCalls == 1);
    CHECK(clipboard.formatChecks >= 1);
    CHECK(clipboard.getClipboardDataCalls == 1);
    CHECK(clipboard.encodeCalls == 1);
    CHECK(clipboard.thumbnailCalls == 1);
    CHECK(std::find(clipboard.requestedFormats.begin(), clipboard.requestedFormats.end(), CF_BITMAP) !=
          clipboard.requestedFormats.end());
    CHECK(clipboard.thumbInput == clipboard.pngBytes);
    CHECK(clipboard.thumbWidth == 160);
    CHECK(clipboard.thumbHeight == 90);

    winclipboardx::HistoryRepository history(*db);
    const auto page = history.ListPage(0, 10, L"");
    REQUIRE(page.size() == 1);
    CHECK(page[0].kind == winclipboardx::ItemKind::Image);
    CHECK(page[0].textContent.empty());
    CHECK(page[0].imageRelPath == expectedImageRelPath);
    CHECK(page[0].thumbRelPath == expectedThumbRelPath);
    CHECK(page[0].dedupKey == L"image:" + expectedFingerprint);
    CHECK(page[0].createdAt == 777);
    CHECK(page[0].updatedAt == 777);

    CHECK(ReadBinaryFile(tempDir.Path() / page[0].imageRelPath) == clipboard.pngBytes);
    CHECK(ReadBinaryFile(tempDir.Path() / page[0].thumbRelPath) == clipboard.thumbBytes);
}

TEST_CASE("clipboard capture service queues thumbnail generation instead of creating it synchronously when configured") {
    ScopedTempDir tempDir(L"capture-images-queued-thumbnails");
    FakeClipboardImageCapture clipboard;
    auto db = winclipboardx::Database::OpenInMemory();
    std::vector<std::tuple<std::wstring, std::wstring, BinaryBuffer, int, int>> queuedThumbnails;

    winclipboardx::ClipboardCaptureOptions options;
    options.readText = []() { return std::optional<std::wstring>{}; };
    options.now = []() { return 778LL; };
    options.imageStoreRoot = tempDir.Path().wstring();
    options.clipboardReadApi = clipboard.MakeReadHooks();
    options.clipboardImageCodec = clipboard.MakeCodecHooks();
    options.imageThumbnailMaxWidth = 180;
    options.imageThumbnailMaxHeight = 100;
    options.queueThumbnailGeneration =
        [&queuedThumbnails](
            const std::wstring& originalAbsPath,
            const std::wstring& thumbAbsPath,
            const BinaryBuffer& sourcePng,
            const int maxWidth,
            const int maxHeight) {
            queuedThumbnails.emplace_back(originalAbsPath, thumbAbsPath, sourcePng, maxWidth, maxHeight);
        };

    winclipboardx::ClipboardCaptureService service(*db, options);

    const auto result = service.CaptureCurrent();

    const auto expectedFingerprint = HexFingerprint(clipboard.pngBytes);
    const auto expectedImageRelPath =
        (std::filesystem::path(L"images") / L"original" / (expectedFingerprint + L".png")).wstring();
    const auto expectedThumbRelPath =
        (std::filesystem::path(L"images") / L"thumbs" / (expectedFingerprint + L".png")).wstring();

    CHECK(result.inserted == true);
    CHECK(clipboard.encodeCalls == 1);
    CHECK(clipboard.thumbnailCalls == 0);
    REQUIRE(queuedThumbnails.size() == 1);
    CHECK(std::get<0>(queuedThumbnails[0]) == (tempDir.Path() / expectedImageRelPath).wstring());
    CHECK(std::get<1>(queuedThumbnails[0]) == (tempDir.Path() / expectedThumbRelPath).wstring());
    CHECK(std::get<2>(queuedThumbnails[0]) == clipboard.pngBytes);
    CHECK(std::get<3>(queuedThumbnails[0]) == 180);
    CHECK(std::get<4>(queuedThumbnails[0]) == 100);

    winclipboardx::HistoryRepository history(*db);
    const auto page = history.ListPage(0, 10, L"");
    REQUIRE(page.size() == 1);
    CHECK(page[0].thumbRelPath == expectedThumbRelPath);
    CHECK(ReadBinaryFile(tempDir.Path() / page[0].imageRelPath) == clipboard.pngBytes);
    CHECK_FALSE(std::filesystem::exists(tempDir.Path() / page[0].thumbRelPath));
}

TEST_CASE("clipboard capture service ingests PNG clipboard payloads when CF_BITMAP is unavailable") {
    ScopedTempDir tempDir(L"capture-images-png-format");
    auto db = winclipboardx::Database::OpenInMemory();
    const auto pngFormat = ::RegisterClipboardFormatW(L"PNG");
    REQUIRE(pngFormat != 0);

    const BinaryBuffer pngBytes{
        0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A, 0x00, 0x00, 0x00, 0x0D, 0x49, 0x48, 0x44, 0x52,
        0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x06, 0x00, 0x00, 0x00, 0x1F, 0x15, 0xC4,
        0x89, 0x00, 0x00, 0x00, 0x0D, 0x49, 0x44, 0x41, 0x54, 0x78, 0x9C, 0x63, 0xF8, 0xCF, 0xC0, 0xF0,
        0x1F, 0x00, 0x05, 0x00, 0x01, 0xFF, 0x89, 0x99, 0x3D, 0x1D, 0x00, 0x00, 0x00, 0x00, 0x49, 0x45,
        0x4E, 0x44, 0xAE, 0x42, 0x60, 0x82,
    };

    const auto handle = ::GlobalAlloc(GMEM_MOVEABLE, pngBytes.size());
    REQUIRE(handle != nullptr);
    auto* target = static_cast<unsigned char*>(::GlobalLock(handle));
    REQUIRE(target != nullptr);
    std::memcpy(target, pngBytes.data(), pngBytes.size());
    (void)::GlobalUnlock(handle);

    winclipboardx::ClipboardCaptureOptions options;
    options.readText = []() { return std::optional<std::wstring>{}; };
    options.now = []() { return 901LL; };
    options.imageStoreRoot = tempDir.Path().wstring();
    options.clipboardReadApi.openClipboard = [](HWND) { return true; };
    options.clipboardReadApi.closeClipboard = []() { return true; };
    options.clipboardReadApi.isFormatAvailable = [pngFormat](UINT format) { return format == pngFormat; };
    options.clipboardReadApi.getClipboardData = [handle, pngFormat](UINT format) {
        return format == pngFormat ? handle : nullptr;
    };
    options.clipboardImageCodec.createThumbnailPng = [](const BinaryBuffer&, int, int) -> std::optional<BinaryBuffer> {
        return std::nullopt;
    };

    winclipboardx::ClipboardCaptureService service(*db, options);
    const auto result = service.CaptureCurrent();

    CHECK(result.inserted == true);
    CHECK(result.historyId > 0);

    winclipboardx::HistoryRepository history(*db);
    const auto page = history.ListPage(0, 10, L"");
    REQUIRE(page.size() == 1);
    CHECK(page[0].kind == winclipboardx::ItemKind::Image);
    CHECK(page[0].thumbRelPath == page[0].imageRelPath);
    CHECK(page[0].createdAt == 901);
    CHECK(ReadBinaryFile(tempDir.Path() / page[0].imageRelPath) == pngBytes);

    ::GlobalFree(handle);
}

TEST_CASE("clipboard capture service ingests CF_DIB clipboard payloads when CF_BITMAP is unavailable") {
    ScopedTempDir tempDir(L"capture-images-dib-format");
    auto db = winclipboardx::Database::OpenInMemory();
    const auto dibHandle = CreateClipboardDibHandle(1, 1, 0xFF1122EEu);
    REQUIRE(dibHandle != nullptr);

    winclipboardx::ClipboardCaptureOptions options;
    options.readText = []() { return std::optional<std::wstring>{}; };
    options.now = []() { return 902LL; };
    options.imageStoreRoot = tempDir.Path().wstring();
    options.clipboardReadApi.openClipboard = [](HWND) { return true; };
    options.clipboardReadApi.closeClipboard = []() { return true; };
    options.clipboardReadApi.isFormatAvailable = [](UINT format) { return format == CF_DIB; };
    options.clipboardReadApi.getClipboardData = [dibHandle](UINT format) {
        return format == CF_DIB ? dibHandle : nullptr;
    };
    options.clipboardImageCodec.createThumbnailPng = [](const BinaryBuffer&, int, int) -> std::optional<BinaryBuffer> {
        return std::nullopt;
    };

    winclipboardx::ClipboardCaptureService service(*db, options);
    const auto result = service.CaptureCurrent();

    CHECK(result.inserted == true);
    CHECK(result.historyId > 0);

    winclipboardx::HistoryRepository history(*db);
    const auto page = history.ListPage(0, 10, L"");
    REQUIRE(page.size() == 1);
    CHECK(page[0].kind == winclipboardx::ItemKind::Image);
    CHECK(page[0].thumbRelPath == page[0].imageRelPath);
    CHECK(page[0].createdAt == 902);
    CHECK(ReadBinaryFile(tempDir.Path() / page[0].imageRelPath).empty() == false);

    ::GlobalFree(dibHandle);
}

TEST_CASE("clipboard capture service preserves padded DIB pixels after releasing the source") {
    using namespace winclipboardx;
    ScopedTempDir tempDir(L"capture-images-dib-stream");
    auto db = Database::OpenInMemory();
    bool topDown = false, truncated = false, accept = true;
    SUBCASE("bottom-up CF_DIB") {}
    SUBCASE("top-down CF_DIBV5") { topDown = true; }
    SUBCASE("color table extends beyond the snapshot") { truncated = true; }
    SUBCASE("superseded snapshot") { accept = false; }

    // Three BGR pixels per row, followed by three nonzero padding bytes.
    const BYTE pixels[2][12] = {{1, 2, 3, 11, 12, 13, 21, 22, 23, 255, 255, 255},
                                {4, 5, 6, 14, 15, 16, 24, 25, 26, 255, 255, 255}};
    BITMAPV5HEADER header{};
    header.bV5Size = topDown ? sizeof(header) : sizeof(BITMAPINFOHEADER);
    header.bV5Width = 3;
    header.bV5Height = topDown ? -2 : 2;
    header.bV5Planes = 1;
    header.bV5BitCount = 24;
    header.bV5Compression = BI_RGB;
    header.bV5SizeImage = sizeof(pixels);
    header.bV5ClrUsed = truncated ? 256 : 0;
    header.bV5CSType = 0x73524742; // LCS_sRGB without the multi-character literal in MinGW headers.
    header.bV5Intent = LCS_GM_IMAGES;
    std::unique_ptr<std::remove_pointer_t<HGLOBAL>, decltype(&::GlobalFree)> source(
        ::GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, header.bV5Size + sizeof(pixels)), &::GlobalFree);
    REQUIRE(source);
    auto* data = static_cast<BYTE*>(::GlobalLock(source.get()));
    REQUIRE(data != nullptr);
    std::memcpy(data, &header, header.bV5Size);
    std::memcpy(data + header.bV5Size, pixels, sizeof(pixels));
    ::GlobalUnlock(source.get());

    const UINT format = topDown ? CF_DIBV5 : CF_DIB;
    ClipboardCaptureOptions options;
    options.imageStoreRoot = tempDir.Path().wstring();
    options.clipboardReadApi.openClipboard = [](HWND) { return true; };
    options.clipboardReadApi.isFormatAvailable = [format](UINT f) { return f == format; };
    options.clipboardReadApi.getClipboardData = [&](UINT f) { return f == format ? source.get() : nullptr; };
    options.clipboardReadApi.closeClipboard = [&] {
        CHECK((::GlobalFlags(source.get()) & GMEM_LOCKCOUNT) == 0);
        source.reset();
        return true;
    };
    BinaryBuffer queued;
    options.queueThumbnailGeneration = [&](const auto&, const auto&, const BinaryBuffer& png, int, int) {
        CHECK_FALSE(source);
        queued = png;
    };
    ClipboardCaptureService capture(*db, options);
    const auto result = capture.CaptureCurrent([&] { CHECK(source); return accept; });
    CHECK_FALSE(source);
    HistoryRepository history(*db);
    if (!accept || truncated) {
        CHECK_FALSE(result.Changed());
        CHECK(queued.empty());
        CHECK(std::filesystem::is_empty(tempDir.Path()));
        CHECK(history.ListPage(0, 0, L"").totalCount == 0);
        return;
    }
    REQUIRE(result.inserted);
    const auto item = history.GetById(result.historyId);
    REQUIRE(item);
    const auto path = tempDir.Path() / item->imageRelPath;
    const BYTE signature[] = {0x89, 'P', 'N', 'G', 13, 10, 26, 10};
    REQUIRE(queued.size() >= sizeof(signature));
    CHECK(std::memcmp(queued.data(), signature, sizeof(signature)) == 0);
    REQUIRE(ReadBinaryFile(path) == queued);
    CHECK(item->dedupKey == L"image:" + HexFingerprint(queued));

    struct Session {
        ULONG_PTR token = 0;
        ~Session() { if (token) Gdiplus::GdiplusShutdown(token); }
    } session;
    Gdiplus::GdiplusStartupInput input;
    REQUIRE(Gdiplus::GdiplusStartup(&session.token, &input, nullptr) == Gdiplus::Ok);
    Gdiplus::Bitmap png(path.c_str());
    REQUIRE(png.GetLastStatus() == Gdiplus::Ok);
    REQUIRE((png.GetWidth() == 3 && png.GetHeight() == 2));
    for (int y = 0; y < 2; ++y) {
        for (int x = 0; x < 3; ++x) {
            Gdiplus::Color pixel;
            REQUIRE(png.GetPixel(x, y, &pixel) == Gdiplus::Ok);
            const auto* bgr = &pixels[topDown ? y : 1 - y][3 * x];
            CHECK(pixel.GetValue() == Gdiplus::Color(255, bgr[2], bgr[1], bgr[0]).GetValue());
        }
    }
}

TEST_CASE("image recapture never removes the new owner of a reused history ID") {
    using namespace winclipboardx;
    auto db = Database::OpenInMemory();
    ClipboardCaptureService capture(*db);
    HistoryRepository history(*db);
    FavoritesRepository favorites(*db);
    const ClipboardImageContent image{L"image.png", L"thumb.png", L"image:key"};
    const auto first = capture.IngestImage(image, 1);
    REQUIRE(first.inserted);
    history.DeleteById(first.historyId);
    const auto reused = history.InsertText(L"unrelated", L"", true, 2);
    REQUIRE(reused == first.historyId);
    favorites.ToggleFromHistory(history, reused, 2);

    const auto result = capture.IngestImage(image, 3);
    REQUIRE(result.inserted);
    CHECK_FALSE(result.replacedRecentDuplicate);
    CHECK(result.historyId != reused);
    const auto survivor = history.GetById(reused);
    REQUIRE(survivor);
    CHECK(survivor->textContent == L"unrelated");
    CHECK(favorites.GetBySourceHistoryId(reused).has_value());
}

TEST_CASE("image recapture preserves identity metadata and favorite links inside the recent window") {
    using namespace winclipboardx;
    auto db = Database::OpenInMemory();
    ClipboardCaptureOptions options;
    options.recentDuplicateWindow = 2;
    ClipboardCaptureService capture(*db, options);
    HistoryRepository history(*db);
    FavoritesRepository favorites(*db);
    ClipboardImageContent image{L"image.png", L"", L"image:key"};
    const auto id = capture.IngestImage(image, 10).historyId;
    history.IncrementPasteCount(id, 11);
    history.SetPinned(id, true, 12);
    favorites.ToggleFromHistory(history, id, 13);
    image.thumbRelPath = L"repaired.png";
    const auto again = capture.IngestImage(image, 20);
    CHECK_FALSE(again.inserted);
    REQUIRE(again.updatedExisting);
    CHECK(again.replacedRecentDuplicate);
    REQUIRE(again.historyId == id);
    const auto row = history.GetById(id);
    REQUIRE(row);
    CHECK(row->createdAt == 10);
    CHECK(row->updatedAt == 20);
    CHECK(row->orderRank == 20);
    CHECK(row->pasteCount == 1);
    CHECK(row->pinned);
    CHECK(row->thumbRelPath == image.thumbRelPath);
    CHECK(favorites.GetBySourceHistoryId(id).has_value());
    history.SetPinned(id, false, 21);
    capture.IngestText(L"newer text", 22);
    capture.IngestText(L"newest text", 23);
    const auto outside = capture.IngestImage(image, 24);
    CHECK(outside.inserted);
    CHECK(outside.historyId != id);
    CHECK(history.GetById(id).has_value());
}

TEST_CASE("failed image refresh rolls back and image dedup can be disabled") {
    using namespace winclipboardx;
    auto db = Database::OpenInMemory();
    ClipboardCaptureService capture(*db);
    HistoryRepository history(*db);
    const ClipboardImageContent image{L"image.png", L"thumb.png", L"image:key"};
    const auto first = capture.IngestImage(image, 1).historyId;
    db->Execute("CREATE TRIGGER reject_refresh BEFORE UPDATE OF order_rank ON history_items "
                "BEGIN SELECT RAISE(ABORT, 'synthetic failure'); END");
    CHECK_THROWS(capture.IngestImage(image, 2));
    REQUIRE(db->IsAutocommit());
    REQUIRE(history.GetById(first));
    CHECK(history.GetById(first)->updatedAt == 1);
    db->Execute("DROP TRIGGER reject_refresh");
    REQUIRE(capture.IngestImage(image, 3).historyId == first);
    capture.UpdateCaptureSettings(false, 0);
    CHECK(capture.IngestImage(image, 4).historyId != first);
    ClipboardCaptureOptions options;
    options.recentDuplicateWindow = 0;
    ClipboardCaptureService zeroWindow(*db, options);
    CHECK(zeroWindow.IngestImage(image, 5).inserted);
    CHECK(history.ListPage(0, 0, L"").totalCount == 3);
}
