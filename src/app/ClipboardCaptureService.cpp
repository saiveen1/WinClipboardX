#include "app/ClipboardCaptureService.h"

#include "core/ContentFingerprint.h"
#include "storage/ThumbnailWorker.h"

#include <chrono>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <type_traits>
#include <utility>

#include <propidl.h>
#include <gdiplus.h>
#include <objidl.h>

#if defined(__SSE2__) || defined(_M_X64)
#include <emmintrin.h>
#endif

namespace winclipboardx {
namespace {

constexpr UINT kClipboardImageFormat = CF_BITMAP;

long long CurrentUnixTimestampMillis() {
    const auto now = std::chrono::system_clock::now().time_since_epoch();
    return std::chrono::duration_cast<std::chrono::milliseconds>(now).count();
}

std::wstring MakeImageDedupKey(const ClipboardImageContent& image) {
    if (!image.dedupKey.empty()) {
        return image.dedupKey;
    }

    return L"image:" + image.imageRelPath;
}

UINT ClipboardPngFormat() {
    static const UINT format = ::RegisterClipboardFormatW(L"PNG");
    return format;
}

bool DefaultOpenClipboard(HWND ownerWindow) {
    return ::OpenClipboard(ownerWindow) != FALSE;
}

bool DefaultCloseClipboard() {
    return ::CloseClipboard() != FALSE;
}

bool DefaultIsClipboardFormatAvailable(UINT format) {
    return ::IsClipboardFormatAvailable(format) != FALSE;
}

HANDLE DefaultGetClipboardData(UINT format) {
    return ::GetClipboardData(format);
}

const wchar_t* DefaultLockClipboardData(HANDLE handle) {
    return static_cast<const wchar_t*>(::GlobalLock(handle));
}

void DefaultUnlockClipboardData(HANDLE handle) {
    if (handle == nullptr) {
        return;
    }

    (void)::GlobalUnlock(handle);
}

class ScopedGdiplusSession {
public:
    ScopedGdiplusSession() {
        Gdiplus::GdiplusStartupInput startupInput;
        started_ = Gdiplus::GdiplusStartup(&token_, &startupInput, nullptr) == Gdiplus::Ok;
    }

    ~ScopedGdiplusSession() {
        if (started_) {
            Gdiplus::GdiplusShutdown(token_);
        }
    }

    explicit operator bool() const noexcept {
        return started_;
    }

private:
    ULONG_PTR token_ = 0;
    bool started_ = false;
};

std::wstring HexFingerprint(const ClipboardBinaryBuffer& bytes) {
    unsigned long long value = 1469598103934665603ull;
    for (const auto byte : bytes) {
        value ^= static_cast<unsigned long long>(byte);
        value *= 1099511628211ull;
    }

    wchar_t buffer[17] = {};
    swprintf_s(buffer, L"%016llx", value);
    return std::wstring(buffer);
}

bool WriteBinaryFile(const std::filesystem::path& path, const ClipboardBinaryBuffer& bytes) {
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    if (ec) {
        return false;
    }

    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    if (!stream) {
        return false;
    }

    if (!bytes.empty()) {
        stream.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    }
    return stream.good();
}

bool GetPngEncoderClsid(CLSID& clsid) {
    UINT encoderCount = 0;
    UINT encoderBytes = 0;
    if (Gdiplus::GetImageEncodersSize(&encoderCount, &encoderBytes) != Gdiplus::Ok ||
        encoderCount == 0 ||
        encoderBytes == 0) {
        return false;
    }

    std::vector<unsigned char> buffer(encoderBytes);
    auto* encoders = reinterpret_cast<Gdiplus::ImageCodecInfo*>(buffer.data());
    if (Gdiplus::GetImageEncoders(encoderCount, encoderBytes, encoders) != Gdiplus::Ok) {
        return false;
    }

    for (UINT index = 0; index < encoderCount; ++index) {
        if (encoders[index].MimeType != nullptr && std::wcscmp(encoders[index].MimeType, L"image/png") == 0) {
            clsid = encoders[index].Clsid;
            return true;
        }
    }

    return false;
}

struct ReleaseStream {
    void operator()(IStream* stream) const noexcept { stream->Release(); }
};
using ImageStream = std::unique_ptr<IStream, ReleaseStream>;
using GlobalBlock = std::unique_ptr<std::remove_pointer_t<HGLOBAL>, decltype(&::GlobalFree)>;

// A successful stream takes ownership. The argument releases the block on failure.
ImageStream OpenImageStream(GlobalBlock block = {nullptr, &::GlobalFree}) {
    IStream* raw = nullptr;
    if (::CreateStreamOnHGlobal(block.get(), TRUE, &raw) != S_OK || !raw) return {};
    (void)block.release();
    return ImageStream(raw);
}

std::optional<ClipboardBinaryBuffer> SaveBitmapToPngBytes(Gdiplus::Bitmap& bitmap) {
    CLSID encoderClsid{};
    if (!GetPngEncoderClsid(encoderClsid)) {
        return std::nullopt;
    }

    auto stream = OpenImageStream();
    if (!stream) return std::nullopt;
    if (bitmap.Save(stream.get(), &encoderClsid, nullptr) != Gdiplus::Ok) {
        return std::nullopt;
    }

    HGLOBAL global = nullptr;
    if (GetHGlobalFromStream(stream.get(), &global) != S_OK || global == nullptr) {
        return std::nullopt;
    }

    const auto byteCount = ::GlobalSize(global);
    if (byteCount == 0) {
        return std::nullopt;
    }

    auto* data = static_cast<const unsigned char*>(::GlobalLock(global));
    if (data == nullptr) {
        return std::nullopt;
    }

    ClipboardBinaryBuffer bytes(data, data + byteCount);
    (void)::GlobalUnlock(global);
    return bytes;
}

std::optional<ClipboardBinaryBuffer> DefaultEncodeBitmapToPng(HANDLE bitmapHandle) {
    if (bitmapHandle == nullptr) {
        return std::nullopt;
    }

    ScopedGdiplusSession gdiplus;
    if (!gdiplus) {
        return std::nullopt;
    }

    Gdiplus::Bitmap bitmap(static_cast<HBITMAP>(bitmapHandle), nullptr);
    if (bitmap.GetLastStatus() != Gdiplus::Ok) {
        return std::nullopt;
    }

    return SaveBitmapToPngBytes(bitmap);
}

std::optional<ClipboardBinaryBuffer> ReadClipboardHandleBytes(HANDLE handle) {
    if (handle == nullptr) {
        return std::nullopt;
    }

    const auto byteCount = ::GlobalSize(handle);
    if (byteCount == 0) {
        return std::nullopt;
    }

    const auto* data = static_cast<const unsigned char*>(::GlobalLock(handle));
    if (data == nullptr) {
        return std::nullopt;
    }

    ClipboardBinaryBuffer bytes(data, data + byteCount);
    (void)::GlobalUnlock(handle);
    return bytes;
}

std::size_t DibColorTableBytes(const BITMAPINFOHEADER& header) {
    std::size_t tableBytes = 0;
    if (header.biClrUsed != 0) {
        tableBytes = static_cast<std::size_t>(header.biClrUsed) * sizeof(RGBQUAD);
    } else if (header.biBitCount > 0 && header.biBitCount <= 8) {
        tableBytes = (static_cast<std::size_t>(1) << header.biBitCount) * sizeof(RGBQUAD);
    }

    if (header.biCompression == BI_BITFIELDS && header.biSize == sizeof(BITMAPINFOHEADER)) {
        tableBytes += 3 * sizeof(DWORD);
    }
#ifdef BI_ALPHABITFIELDS
    if (header.biCompression == BI_ALPHABITFIELDS && header.biSize == sizeof(BITMAPINFOHEADER)) {
        tableBytes += 4 * sizeof(DWORD);
    }
#endif
    return tableBytes;
}

// Reserve the file header in the private snapshot. Once the clipboard is
// closed, the BMP stream can take ownership without copying the pixels.
struct DibSnapshot {
    GlobalBlock memory{nullptr, &::GlobalFree};
    BITMAPINFOHEADER header{};
    DWORD size = 0;
};

std::optional<DibSnapshot> ReadClipboardDib(HANDLE source) {
    const auto bytes = source ? ::GlobalSize(source) : 0;
    if (!bytes) return std::nullopt;

    // Unavailable handles permit format fallback. A present but invalid DIB
    // still takes precedence and is rejected after the snapshot is confirmed.
    if (bytes < sizeof(BITMAPINFOHEADER) ||
        bytes > (std::numeric_limits<DWORD>::max)() - sizeof(BITMAPFILEHEADER)) {
        return DibSnapshot{};
    }

    DibSnapshot result;
    result.size = static_cast<DWORD>(sizeof(BITMAPFILEHEADER) + bytes);
    result.memory.reset(::GlobalAlloc(GMEM_MOVEABLE, result.size));
    if (!result.memory) return DibSnapshot{};
    auto* buffer = static_cast<BYTE*>(::GlobalLock(result.memory.get()));
    if (!buffer) return DibSnapshot{};
    const auto* data = ::GlobalLock(source);
    if (data) {
        std::memcpy(buffer + sizeof(BITMAPFILEHEADER), data, bytes);
        (void)::GlobalUnlock(source);
        // The 14-byte BMP header leaves the DIB unaligned.
        std::memcpy(&result.header, buffer + sizeof(BITMAPFILEHEADER), sizeof(result.header));
    }
    (void)::GlobalUnlock(result.memory.get());
    if (!data) return std::nullopt;
    return result;
}

std::optional<ClipboardBinaryBuffer> DefaultEncodeDibToPng(DibSnapshot dib) {
    if (!dib.memory) return std::nullopt;
    const auto dibBytes = dib.size - sizeof(BITMAPFILEHEADER);
    const auto& header = dib.header;
    if (header.biSize < sizeof(BITMAPINFOHEADER) || dibBytes < static_cast<std::size_t>(header.biSize)) {
        return std::nullopt;
    }

    const auto pixelDataOffset = static_cast<std::size_t>(header.biSize) + DibColorTableBytes(header);
    if (dibBytes < pixelDataOffset) {
        return std::nullopt;
    }

    BITMAPFILEHEADER fileHeader{};
    fileHeader.bfType = 0x4D42;
    fileHeader.bfOffBits = static_cast<DWORD>(sizeof(BITMAPFILEHEADER) + pixelDataOffset);
    fileHeader.bfSize = dib.size;

    ScopedGdiplusSession gdiplus;
    if (!gdiplus) {
        return std::nullopt;
    }

    auto stream = OpenImageStream(std::move(dib.memory));
    if (!stream) return std::nullopt;

    // GlobalAlloc can round the allocation up. Expose exactly the captured bytes.
    ULARGE_INTEGER size{};
    size.QuadPart = fileHeader.bfSize;
    ULONG written = 0;
    if (stream->SetSize(size) != S_OK ||
        stream->Write(&fileHeader, sizeof(fileHeader), &written) != S_OK || written != sizeof(fileHeader)) {
        return std::nullopt;
    }

    LARGE_INTEGER origin{};
    if (stream->Seek(origin, STREAM_SEEK_SET, nullptr) != S_OK) {
        return std::nullopt;
    }

    std::unique_ptr<Gdiplus::Bitmap> bitmap(Gdiplus::Bitmap::FromStream(stream.get(), FALSE));
    if (!bitmap || bitmap->GetLastStatus() != Gdiplus::Ok) {
        return std::nullopt;
    }

    return SaveBitmapToPngBytes(*bitmap);
}

std::optional<ClipboardBinaryBuffer> RenderThumbnailPng(ImageStream snapshot, int maxWidth, int maxHeight) {
    ScopedGdiplusSession gdiplus;
    if (!gdiplus) return std::nullopt;
    // GDI+ can read lazily. Release the bitmap, its stream, then the session.
    const auto stream = std::move(snapshot);
    LARGE_INTEGER origin{};
    if (stream->Seek(origin, STREAM_SEEK_SET, nullptr) != S_OK) {
        return std::nullopt;
    }

    std::unique_ptr<Gdiplus::Bitmap> source(Gdiplus::Bitmap::FromStream(stream.get(), FALSE));
    if (!source || source->GetLastStatus() != Gdiplus::Ok) {
        return std::nullopt;
    }

    const auto metrics = ThumbnailWorker::ClampForPreview(
        static_cast<int>(source->GetWidth()),
        static_cast<int>(source->GetHeight()),
        maxWidth,
        maxHeight);
    if (metrics.width <= 0 || metrics.height <= 0) {
        return std::nullopt;
    }

    Gdiplus::Bitmap thumbnail(metrics.width, metrics.height, PixelFormat32bppARGB);
    if (thumbnail.GetLastStatus() != Gdiplus::Ok) {
        return std::nullopt;
    }

    Gdiplus::Graphics graphics(&thumbnail);
    if (graphics.GetLastStatus() != Gdiplus::Ok) {
        return std::nullopt;
    }

    graphics.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
    graphics.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHighQuality);
    graphics.SetCompositingQuality(Gdiplus::CompositingQualityHighQuality);
    if (graphics.DrawImage(source.get(), 0, 0, metrics.width, metrics.height) != Gdiplus::Ok) {
        return std::nullopt;
    }

    return SaveBitmapToPngBytes(thumbnail);
}

std::optional<ClipboardBinaryBuffer> DefaultCreateThumbnailPng(
    const ClipboardBinaryBuffer& sourcePng, int maxWidth, int maxHeight) {
    if (sourcePng.empty() || maxWidth <= 0 || maxHeight <= 0) return std::nullopt;

    auto stream = OpenImageStream();
    if (!stream) return std::nullopt;
    ULONG written = 0;
    if (stream->Write(sourcePng.data(), static_cast<ULONG>(sourcePng.size()), &written) != S_OK ||
        written != sourcePng.size()) return std::nullopt;
    return RenderThumbnailPng(std::move(stream), maxWidth, maxHeight);
}

class ClipboardLease {
public:
    explicit ClipboardLease(const ClipboardReadApiHooks& hooks) : hooks_(hooks) {}
    ~ClipboardLease() { Close(); }

    bool Open() {
        if (!held_) held_ = hooks_.openClipboard ? hooks_.openClipboard(nullptr) : DefaultOpenClipboard(nullptr);
        return held_;
    }
    void Close() {
        if (std::exchange(held_, false)) {
            if (hooks_.closeClipboard) hooks_.closeClipboard(); else DefaultCloseClipboard();
        }
    }
private:
    const ClipboardReadApiHooks& hooks_;
    bool held_ = false;
};

std::optional<ClipboardImageContent> ReadClipboardImage(const ClipboardCaptureOptions& options,
    ClipboardLease& clipboard, const std::function<bool()>& acceptSnapshot) {

    const auto isFormatAvailable = options.clipboardReadApi.isFormatAvailable
        ? options.clipboardReadApi.isFormatAvailable
        : DefaultIsClipboardFormatAvailable;
    const auto getClipboardData = options.clipboardReadApi.getClipboardData
        ? options.clipboardReadApi.getClipboardData
        : DefaultGetClipboardData;

    std::optional<ClipboardBinaryBuffer> encodedImage;
    const auto pngFormat = ClipboardPngFormat();
    if (pngFormat != 0 && isFormatAvailable(pngFormat)) {
        encodedImage = ReadClipboardHandleBytes(getClipboardData(pngFormat));
    }

    std::optional<DibSnapshot> dibImage;
    if ((!encodedImage.has_value() || encodedImage->empty()) && isFormatAvailable(CF_DIBV5)) {
        dibImage = ReadClipboardDib(getClipboardData(CF_DIBV5));
    }
    if ((!encodedImage.has_value() || encodedImage->empty()) &&
        !dibImage && isFormatAvailable(CF_DIB)) {
        dibImage = ReadClipboardDib(getClipboardData(CF_DIB));
    }

    struct OwnedBitmap {
        HBITMAP handle = nullptr;
        ~OwnedBitmap() { if (handle != nullptr) { ::DeleteObject(handle); } }
    } bitmapCopy;
    if ((!encodedImage.has_value() || encodedImage->empty()) &&
        !dibImage && isFormatAvailable(kClipboardImageFormat)) {
        const auto bitmapHandle = getClipboardData(kClipboardImageFormat);
        if (bitmapHandle != nullptr) {
            if (options.clipboardImageCodec.encodeBitmapToPng) {
                // Injected codecs may use synthetic handles which CopyImage cannot clone.
                encodedImage = options.clipboardImageCodec.encodeBitmapToPng(bitmapHandle);
            } else {
                bitmapCopy.handle = static_cast<HBITMAP>(::CopyImage(
                    bitmapHandle, IMAGE_BITMAP, 0, 0, LR_CREATEDIBSECTION));
            }
        }
    }

    // Clipboard-owned memory/handles cannot be used after closing. The buffers and
    // bitmap above are ours, so encoding and disk I/O no longer block other apps.
    if (acceptSnapshot && !acceptSnapshot()) return std::nullopt;
    clipboard.Close();
    if (dibImage) {
        encodedImage = DefaultEncodeDibToPng(std::move(*dibImage));
    } else if (bitmapCopy.handle != nullptr) {
        encodedImage = DefaultEncodeBitmapToPng(bitmapCopy.handle);
    }

    if (!encodedImage.has_value() || encodedImage->empty()) {
        return std::nullopt;
    }

    const auto imageFingerprint = HexFingerprint(*encodedImage);
    const auto imageRelPath =
        (std::filesystem::path(L"images") / L"original" / (imageFingerprint + L".png")).wstring();
    const auto thumbRelPath = ThumbnailWorker::ThumbPathForTest(imageRelPath);
    const auto storeRoot = std::filesystem::path(options.imageStoreRoot);
    std::error_code fileError;
    const auto originalExists = std::filesystem::is_regular_file(storeRoot / imageRelPath, fileError) &&
        std::filesystem::file_size(storeRoot / imageRelPath, fileError) == encodedImage->size() && !fileError;
    if (!originalExists && !WriteBinaryFile(storeRoot / imageRelPath, *encodedImage)) {
        return std::nullopt;
    }

    std::wstring storedThumbRelPath = imageRelPath;
    const auto thumbnailExists = std::filesystem::is_regular_file(storeRoot / thumbRelPath, fileError) &&
        std::filesystem::file_size(storeRoot / thumbRelPath, fileError) > 0 && !fileError;
    if (thumbnailExists) {
        storedThumbRelPath = thumbRelPath;
    } else if (options.queueThumbnailGeneration) {
        options.queueThumbnailGeneration(
            (storeRoot / imageRelPath).wstring(),
            (storeRoot / thumbRelPath).wstring(),
            *encodedImage,
            options.imageThumbnailMaxWidth,
            options.imageThumbnailMaxHeight);
        storedThumbRelPath = thumbRelPath;
    } else {
        const auto createThumbnailPng = options.clipboardImageCodec.createThumbnailPng
            ? options.clipboardImageCodec.createThumbnailPng
            : DefaultCreateThumbnailPng;
        if (const auto thumbnail = createThumbnailPng(
                *encodedImage,
                options.imageThumbnailMaxWidth,
                options.imageThumbnailMaxHeight);
            thumbnail.has_value() && !thumbnail->empty() && WriteBinaryFile(storeRoot / thumbRelPath, *thumbnail)) {
            storedThumbRelPath = thumbRelPath;
        }
    }

    return ClipboardImageContent{
        imageRelPath,
        storedThumbRelPath,
        L"image:" + imageFingerprint,
    };
}

const wchar_t* FindClipboardTerminator(const wchar_t* text, std::size_t units) {
#if defined(__SSE2__) || defined(_M_X64)
    if (sizeof(wchar_t) == 2 && units >= 128) {
        const auto zeros = [](const wchar_t* p) {
            __m128i lo, hi;
            std::memcpy(&lo, p, sizeof(lo));
            std::memcpy(&hi, p + 8, sizeof(hi));
            // Signed saturation preserves zero exactly, including for units with the high bit set.
            return _mm_cmpeq_epi8(_mm_packs_epi16(lo, hi), _mm_setzero_si128());
        };
        do {
            // Combining the two halves loses their order. Resolve only the first matching block.
            if (_mm_movemask_epi8(_mm_or_si128(zeros(text), zeros(text + 16))))
                return std::wmemchr(text, L'\0', 32);
            text += 32;
            units -= 32;
        } while (units >= 32);
    }
#endif
    return units ? std::wmemchr(text, L'\0', units) : nullptr;
}

std::optional<std::wstring> ReadClipboardText(const ClipboardReadApiHooks& hooks) {

    const auto isFormatAvailable =
        hooks.isFormatAvailable ? hooks.isFormatAvailable : DefaultIsClipboardFormatAvailable;
    if (!isFormatAvailable(CF_UNICODETEXT)) {
        return std::nullopt;
    }

    const auto getClipboardData = hooks.getClipboardData ? hooks.getClipboardData : DefaultGetClipboardData;
    const auto dataHandle = getClipboardData(CF_UNICODETEXT);
    if (dataHandle == nullptr) {
        return std::nullopt;
    }

    const auto bytes = hooks.clipboardDataSize ? hooks.clipboardDataSize(dataHandle) : ::GlobalSize(dataHandle);
    const auto capacity = bytes / sizeof(wchar_t);
    if (capacity == 0) return std::nullopt;

    const auto lockClipboardData = hooks.lockClipboardData ? hooks.lockClipboardData : DefaultLockClipboardData;
    const auto* text = lockClipboardData(dataHandle);
    if (text == nullptr) {
        return std::nullopt;
    }

    const auto unlockClipboardData =
        hooks.unlockClipboardData ? hooks.unlockClipboardData : DefaultUnlockClipboardData;
    struct ScopedClipboardUnlocker {
        HANDLE handle = nullptr;
        std::function<void(HANDLE)> unlock;

        ~ScopedClipboardUnlocker() {
            if (handle != nullptr && unlock) {
                unlock(handle);
            }
        }
    } clipboardUnlocker{dataHandle, unlockClipboardData};

    const auto* end = FindClipboardTerminator(text, capacity);
    if (!end) return std::nullopt;
    return std::wstring(text, end);
}

}  // namespace

ClipboardCaptureService::ClipboardCaptureService(Database& database, ClipboardCaptureOptions options)
    : options_(std::move(options)),
      database_(database),
      history_(database) {}

std::optional<ClipboardBinaryBuffer> ClipboardCaptureService::CreateThumbnailPng(
    const ClipboardBinaryBuffer& sourcePng, const int maxWidth, const int maxHeight) {
    return DefaultCreateThumbnailPng(sourcePng, maxWidth, maxHeight);
}

std::optional<ClipboardBinaryBuffer> ClipboardCaptureService::CreateThumbnailPngFromFile(
    const std::wstring& path, int maxWidth, int maxHeight, const ClipboardThumbnailCodec& codec) {
    // Keep cleanup and replacement possible while taking one snapshot of the opened file.
    const auto raw = ::CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (raw == INVALID_HANDLE_VALUE) return std::nullopt;
    std::unique_ptr<void, decltype(&::CloseHandle)> file(raw, &::CloseHandle);
    LARGE_INTEGER size{};
    if (!::GetFileSizeEx(raw, &size) || size.QuadPart <= 0 || size.QuadPart > 256LL * 1024 * 1024)
        return std::nullopt;
    const auto length = static_cast<DWORD>(size.QuadPart);
    const auto readSnapshot = [&](void* destination) {
        DWORD read = 0;
        const bool complete = ::ReadFile(file.get(), destination, length, &read, nullptr) && read == length;
        file.reset(); // No source handle during decoding or an injected callback.
        return complete;
    };
    if (codec) {
        ClipboardBinaryBuffer bytes(length);
        if (!readSnapshot(bytes.data())) return std::nullopt;
        return codec(bytes, maxWidth, maxHeight);
    }
    if (maxWidth <= 0 || maxHeight <= 0) return std::nullopt;

    GlobalBlock block(::GlobalAlloc(GMEM_MOVEABLE, length), &::GlobalFree);
    if (!block) return std::nullopt;
    auto stream = OpenImageStream(std::move(block));
    if (!stream) return std::nullopt;
    // Size the stream before obtaining its handle. Rounding and SetSize may change the block.
    ULARGE_INTEGER exact{};
    exact.QuadPart = length;
    HGLOBAL memory = nullptr;
    if (stream->SetSize(exact) != S_OK ||
        ::GetHGlobalFromStream(stream.get(), &memory) != S_OK || !memory) return std::nullopt;
    auto* buffer = ::GlobalLock(memory);
    if (!buffer) return std::nullopt;
    const bool complete = readSnapshot(buffer);
    ::SetLastError(NO_ERROR);
    if (!::GlobalUnlock(memory) && ::GetLastError() != NO_ERROR) return std::nullopt;
    if (!complete) return std::nullopt;
    return RenderThumbnailPng(std::move(stream), maxWidth, maxHeight);
}

bool ClipboardCaptureService::UpdateCaptureSettings(
    const bool replaceRecentDuplicates, const unsigned int historyLimit) {
    const bool trimHistory = options_.historyLimit != historyLimit && historyLimit > 0;
    if (trimHistory) history_.TrimToLimit(historyLimit);
    // Only publish the settings once trimming succeeds; a busy/failed write can be retried.
    options_.replaceRecentDuplicates = replaceRecentDuplicates;
    options_.historyLimit = historyLimit;
    return trimHistory;
}

ClipboardCaptureResult ClipboardCaptureService::CaptureCurrent(const std::function<bool()>& acceptSnapshot) {
    return Capture(true, true, acceptSnapshot);
}

ClipboardCaptureResult ClipboardCaptureService::CaptureCurrentText() {
    return Capture(true, false, {});
}

ClipboardCaptureResult ClipboardCaptureService::CaptureCurrentImage() {
    return Capture(false, true, {});
}

ClipboardCaptureResult ClipboardCaptureService::IngestText(const std::wstring& text, const long long timestamp) {
    if (text.empty()) {
        return {};
    }

    ClipboardCaptureResult result;
    const FingerprintedText content(text);
    if (options_.ignoreTextDedupKey && options_.ignoreTextDedupKey(content.key)) {
        result.ignoredInternalWrite = true;
        return result;
    }

    database_.Execute("BEGIN IMMEDIATE");
    try {
        const auto duplicate = options_.replaceRecentDuplicates
            ? history_.FindExactTextId(content) : std::nullopt;
        if (duplicate.has_value()) {
            history_.RefreshCapturedText(*duplicate, timestamp);
            result.historyId = *duplicate;
            result.updatedExisting = true;
            result.replacedRecentDuplicate = true;
        } else {
            result.historyId = history_.InsertCapturedText(content, timestamp);
            result.inserted = result.historyId > 0;
        }
        if (result.inserted && options_.historyLimit > 0U) {
            history_.TrimToLimit(options_.historyLimit);
        }

        database_.Execute("COMMIT");
    } catch (...) {
        if (!database_.IsAutocommit()) {
            try {
                database_.Execute("ROLLBACK");
            } catch (...) {
            }
        }
        throw;
    }

    return result;
}

ClipboardCaptureResult ClipboardCaptureService::IngestImage(
    const ClipboardImageContent& image,
    const long long timestamp) {
    if (image.imageRelPath.empty()) {
        return {};
    }

    ClipboardCaptureResult result;
    const auto dedupKey = MakeImageDedupKey(image);
    if (options_.ignoreImageDedupKey && options_.ignoreImageDedupKey(dedupKey)) {
        result.ignoredInternalWrite = true;
        return result;
    }

    database_.Execute("BEGIN IMMEDIATE");
    try {
        const auto recent = options_.replaceRecentDuplicates && options_.recentDuplicateWindow > 0
            ? history_.RefreshRecentImage(dedupKey, image.imageRelPath, image.thumbRelPath,
                                          options_.recentDuplicateWindow, timestamp) : std::nullopt;
        if (recent) {
            result.historyId = *recent;
            result.updatedExisting = result.replacedRecentDuplicate = true;
        } else {
            result.historyId = history_.InsertImage(image.imageRelPath, image.thumbRelPath, dedupKey, false, timestamp);
            result.inserted = result.historyId > 0;
        }
        if (result.inserted && options_.historyLimit > 0U) {
            history_.TrimToLimit(options_.historyLimit);
        }

        database_.Execute("COMMIT");
    } catch (...) {
        if (!database_.IsAutocommit()) {
            try {
                database_.Execute("ROLLBACK");
            } catch (...) {
            }
        }
        throw;
    }

    return result;
}

long long ClipboardCaptureService::ResolveTimestamp() const {
    if (options_.now) {
        return options_.now();
    }

    return CurrentUnixTimestampMillis();
}

ClipboardCaptureResult ClipboardCaptureService::Capture(const bool wantText, const bool wantImage,
    const std::function<bool()>& acceptSnapshot) {
    const auto timestamp = ResolveTimestamp();
    ClipboardLease clipboard(options_.clipboardReadApi);
    ClipboardCaptureResult busy;
    busy.retryable = true;
    if (wantText) {
        if (!options_.readText && !clipboard.Open()) return busy;
        const auto text = options_.readText ? options_.readText() : ReadClipboardText(options_.clipboardReadApi);
        if (text && !text->empty()) {
            if (acceptSnapshot && !acceptSnapshot()) return {};
            clipboard.Close();
            return IngestText(*text, timestamp);
        }
    }
    if (!wantImage) return {};
    std::optional<ClipboardImageContent> image;
    if (options_.readImage) {
        clipboard.Close();
        image = options_.readImage();
        if (acceptSnapshot && !acceptSnapshot()) return {};
    } else if (!options_.imageStoreRoot.empty()) {
        if (!clipboard.Open()) return busy;
        image = ReadClipboardImage(options_, clipboard, acceptSnapshot);
    }
    return image ? IngestImage(*image, timestamp) : ClipboardCaptureResult{};
}

}  // namespace winclipboardx
