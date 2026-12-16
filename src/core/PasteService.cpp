#include "core/PasteService.h"

#include "app/AppPaths.h"
#include "app/DataRootLocator.h"
#include "core/ContentFingerprint.h"

#include <array>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <utility>
#include <vector>

#include <propidl.h>
#include <gdiplus.h>
#include <shlobj.h>

namespace winclipboardx {
namespace {

bool DefaultOpenClipboard(HWND ownerWindow) {
    return ::OpenClipboard(ownerWindow) != FALSE;
}

bool DefaultCloseClipboard() {
    return ::CloseClipboard() != FALSE;
}

bool DefaultEmptyClipboard() {
    return ::EmptyClipboard() != FALSE;
}

HGLOBAL DefaultGlobalAlloc(UINT flags, SIZE_T bytes) {
    return ::GlobalAlloc(flags, bytes);
}

void* DefaultGlobalLock(HGLOBAL handle) {
    return ::GlobalLock(handle);
}

bool DefaultGlobalUnlock(HGLOBAL handle) {
    // This block has one lock; zero with no error means the lock count reached zero.
    ::SetLastError(NO_ERROR);
    return ::GlobalUnlock(handle) == FALSE && ::GetLastError() == NO_ERROR;
}

HANDLE DefaultSetClipboardData(UINT format, HGLOBAL handle) {
    return ::SetClipboardData(format, handle);
}

void DefaultGlobalFree(HGLOBAL handle) {
    if (handle == nullptr) {
        return;
    }

    (void)::GlobalFree(handle);
}

UINT DefaultSendInput(UINT count, const INPUT* inputs, int inputSize) {
    return ::SendInput(count, const_cast<LPINPUT>(inputs), inputSize);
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

HBITMAP DefaultLoadBitmapFromFile(const std::wstring& imagePath) {
    if (imagePath.empty()) {
        return nullptr;
    }

    ScopedGdiplusSession gdiplus;
    if (!gdiplus) {
        return nullptr;
    }

    Gdiplus::Bitmap bitmap(imagePath.c_str(), FALSE);
    if (bitmap.GetLastStatus() != Gdiplus::Ok) {
        return nullptr;
    }

    HBITMAP handle = nullptr;
    if (bitmap.GetHBITMAP(Gdiplus::Color::Transparent, &handle) != Gdiplus::Ok) {
        return nullptr;
    }

    return handle;
}

void DefaultDeleteBitmap(HBITMAP bitmap) {
    if (bitmap == nullptr) {
        return;
    }

    (void)::DeleteObject(bitmap);
}

std::mutex& DefaultImageStoreRootMutex() {
    static std::mutex mutex;
    return mutex;
}

std::wstring& DefaultImageStoreRootStorage() {
    static std::wstring root;
    return root;
}

std::wstring ImageDedupKeyForClipboardWrite(const HistoryItem& item) {
    if (!item.dedupKey.empty()) {
        return item.dedupKey;
    }
    return item.imageRelPath.empty() ? L"" : L"image:" + item.imageRelPath;
}

struct ScopedClipboardCloser {
    std::function<bool()> closeClipboard;

    ~ScopedClipboardCloser() {
        if (closeClipboard) {
            (void)closeClipboard();
        }
    }
};

struct ScopedGlobalFree {
    const std::function<void(HGLOBAL)>& freeMemory;
    HGLOBAL handle = nullptr;
    ~ScopedGlobalFree() {
        if (handle != nullptr) {
            if (freeMemory) {
                freeMemory(handle);
            } else {
                DefaultGlobalFree(handle);
            }
        }
    }
};

struct ScopedBitmapDelete {
    HBITMAP bitmap = nullptr;
    const std::function<void(HBITMAP)>& deleteBitmap;
    bool release = true;

    ~ScopedBitmapDelete() {
        if (release && bitmap != nullptr && deleteBitmap) {
            deleteBitmap(bitmap);
        }
    }
};

UINT PngClipboardFormat() {
    static const UINT format = ::RegisterClipboardFormatW(L"PNG");
    return format;
}

UINT PreferredDropEffectFormat() {
    static const UINT format = ::RegisterClipboardFormatW(L"Preferred DropEffect");
    return format;
}

std::vector<unsigned char> CreateFileDropBytes(const std::wstring& path) {
    if (path.empty()) {
        return {};
    }

    const auto pathBytes = (path.size() + 2) * sizeof(wchar_t);
    std::vector<unsigned char> bytes(sizeof(DROPFILES) + pathBytes, 0);
    auto* dropFiles = reinterpret_cast<DROPFILES*>(bytes.data());
    dropFiles->pFiles = sizeof(DROPFILES);
    dropFiles->fWide = TRUE;

    auto* destination = reinterpret_cast<wchar_t*>(bytes.data() + sizeof(DROPFILES));
    std::memcpy(destination, path.c_str(), path.size() * sizeof(wchar_t));
    destination[path.size()] = L'\0';
    destination[path.size() + 1] = L'\0';
    return bytes;
}

std::vector<unsigned char> CreatePreferredDropEffectBytes() {
    const DWORD dropEffect = DROPEFFECT_COPY;
    std::vector<unsigned char> bytes(sizeof(dropEffect), 0);
    std::memcpy(bytes.data(), &dropEffect, sizeof(dropEffect));
    return bytes;
}

template<typename Fill>
bool FillClipboardMemory(
    ScopedGlobalFree& memory,
    const size_t size,
    const UINT flags,
    const PasteService::ClipboardWriteApiHooks& clipboardHooks,
    Fill fill) {
    if (size == 0) {
        return false;
    }

    memory.handle = clipboardHooks.globalAlloc
        ? clipboardHooks.globalAlloc(flags, size) : DefaultGlobalAlloc(flags, size);
    if (memory.handle == nullptr) {
        return false;
    }

    auto* buffer = clipboardHooks.globalLock
        ? clipboardHooks.globalLock(memory.handle) : DefaultGlobalLock(memory.handle);
    if (buffer == nullptr) {
        return false;
    }

    fill(static_cast<unsigned char*>(buffer));
    return clipboardHooks.globalUnlock
        ? clipboardHooks.globalUnlock(memory.handle) : DefaultGlobalUnlock(memory.handle);
}

bool PrepareClipboardMemory(
    ScopedGlobalFree& memory, const void* data, size_t size, const PasteService::ClipboardWriteApiHooks& hooks) {
    return FillClipboardMemory(memory, size, GMEM_MOVEABLE, hooks,
        [&](unsigned char* buffer) { std::memcpy(buffer, data, size); });
}

bool PrepareOptionalPng(
    ScopedGlobalFree& png, const std::wstring& path, const PasteService::ClipboardWriteApiHooks& hooks) {
    std::ifstream stream(std::filesystem::path(path), std::ios::binary | std::ios::ate);
    if (!stream) return true;
    const std::streamoff size = stream.tellg();
    if (size <= 0 || !stream.seekg(0, std::ios::beg)) return true;

    // A short read drops only PNG. Still unlock the block and fail preparation on any memory error.
    ScopedGlobalFree candidate{hooks.globalFree};
    bool complete = false;
    const auto fill = [&](unsigned char* buffer) {
        stream.read(reinterpret_cast<char*>(buffer), static_cast<std::streamsize>(size));
        complete = stream && stream.gcount() == size;
    };
    if (!FillClipboardMemory(candidate, static_cast<size_t>(size), GMEM_MOVEABLE, hooks, fill)) return false;
    if (complete) png.handle = std::exchange(candidate.handle, nullptr);
    return true;
}

bool PrepareOptionalDib(
    ScopedGlobalFree& dib, HBITMAP bitmap, const PasteService::ClipboardWriteApiHooks& hooks) {
    BITMAP sourceBitmap{};
    if (::GetObjectW(bitmap, sizeof(sourceBitmap), &sourceBitmap) != sizeof(sourceBitmap) ||
        sourceBitmap.bmWidth <= 0 || sourceBitmap.bmHeight <= 0) {
        return true;  // Bitmap conversion is optional.
    }

    // Both dimensions are positive signed LONGs, so their product times four fits in 64 bits.
    const auto pixelBytes = static_cast<ULONGLONG>(sourceBitmap.bmWidth) * sourceBitmap.bmHeight * 4;
    if (pixelBytes > (std::numeric_limits<DWORD>::max)() ||
        pixelBytes > (std::numeric_limits<SIZE_T>::max)() - sizeof(BITMAPINFOHEADER)) {
        return true;
    }

    struct MemoryDC {
        HDC handle = ::CreateCompatibleDC(nullptr);
        ~MemoryDC() {
            if (handle != nullptr) {
                ::DeleteDC(handle);
            }
        }
    } dc;
    if (dc.handle == nullptr) {
        return true;
    }

    ScopedGlobalFree candidate{hooks.globalFree};
    bool complete = false;
    const auto size = sizeof(BITMAPINFOHEADER) + static_cast<SIZE_T>(pixelBytes);
    const auto fill = [&](unsigned char* buffer) {
        auto* info = reinterpret_cast<BITMAPINFO*>(buffer);
        auto& header = info->bmiHeader;
        header = {};
        header.biSize = sizeof(BITMAPINFOHEADER);
        header.biWidth = sourceBitmap.bmWidth;
        header.biHeight = sourceBitmap.bmHeight;
        header.biPlanes = 1;
        header.biBitCount = 32;
        header.biCompression = BI_RGB;
        header.biSizeImage = static_cast<DWORD>(pixelBytes);
        complete = ::GetDIBits(dc.handle, bitmap, 0, static_cast<UINT>(sourceBitmap.bmHeight),
            buffer + sizeof(BITMAPINFOHEADER), info, DIB_RGB_COLORS) == sourceBitmap.bmHeight;
    };
    // Zero even reserved pixel bytes or allocation padding that GDI need not write.
    if (!FillClipboardMemory(candidate, size, GMEM_MOVEABLE | GMEM_ZEROINIT, hooks, fill)) {
        return false;  // Allocation, lock and unlock failures abort the whole write.
    }
    if (complete) {
        dib.handle = std::exchange(candidate.handle, nullptr);
    }
    return true;
}

bool PublishClipboardMemoryFormat(
    const UINT format,
    ScopedGlobalFree& memory,
    const std::function<HANDLE(UINT, HGLOBAL)>& setClipboardData) {
    if (memory.handle == nullptr || setClipboardData(format, memory.handle) == nullptr) {
        return false;
    }

    memory.handle = nullptr;  // Clipboard owns it now.
    return true;
}

}  // namespace

PasteService::PasteService(HistoryRepository& history, ClipboardWatcher& watcher, HWND ownerWindow, PlatformHooks hooks)
    : history_(history), watcher_(watcher), ownerWindow_(ownerWindow), platformHooks_(std::move(hooks)) {}

PasteService::PasteService(
    HistoryRepository& history,
    ClipboardWatcher& watcher,
    WriteClipboardHandler writeClipboard,
    InvokePasteHandler invokePaste,
    WriteImageClipboardHandler writeImageClipboard,
    PlatformHooks platformHooks)
    : PasteService(history, watcher, watcher.MessageWindow(), std::move(platformHooks)) {
    writeClipboard_ = std::move(writeClipboard);
    invokePaste_ = std::move(invokePaste);
    writeImageClipboard_ = std::move(writeImageClipboard);
}

void PasteService::SetDefaultImageStoreRoot(std::wstring root) {
    std::lock_guard<std::mutex> lock(DefaultImageStoreRootMutex());
    DefaultImageStoreRootStorage() = std::move(root);
}

bool PasteService::PasteHistoryItem(const long long id, const bool moveToTop, const long long now) {
    const auto item = history_.GetById(id);
    if (!item.has_value()) {
        return false;
    }

    if (!TryWriteHistoryItemToClipboard(*item)) {
        return false;
    }

    if (!TryInvokePaste()) {
        return false;
    }

    try {
        if (moveToTop) {
            history_.MoveToTop(id, now);
        } else {
            history_.IncrementPasteCount(id, now);
        }
    } catch (const std::runtime_error&) {
        // Paste was sent; drop this statistics update without retrying either operation.
        ::OutputDebugStringW(L"WinClipboardX: history paste statistics update failed.\n");
    }

    return true;
}

bool PasteService::PasteFavoriteItem(FavoriteItem item) {
    HistoryItem historyItem;
    historyItem.kind = item.kind;
    historyItem.textContent = std::move(item.textContent);
    historyItem.imageRelPath = std::move(item.imageRelPath);
    historyItem.thumbRelPath = std::move(item.thumbRelPath);
    return TryWriteHistoryItemToClipboard(historyItem) && TryInvokePaste();
}

bool PasteService::TryWriteHistoryItemToClipboard(const HistoryItem& item) const {
    if (item.kind == ItemKind::Image && (writeClipboard_ || writeImageClipboard_)) {
        watcher_.TrackInternalImageDedup(ImageDedupKeyForClipboardWrite(item), 5000);
    } else if (item.kind == ItemKind::Text && writeClipboard_) {
        // An injected writer needs the capture fingerprint, not a possibly stale stored key.
        watcher_.TrackInternalTextDedup(ContentFingerprint::ForText(item.textContent), 5000);
    }

    if (writeClipboard_) {
        return writeClipboard_(item);
    }

    if (item.kind == ItemKind::Image) {
        return TryWriteImageToClipboard(item);
    }

    return TryWriteTextToClipboard(item.textContent);
}

bool PasteService::TryWriteTextToClipboard(const std::wstring& text) const {
    const auto& hooks = platformHooks_.clipboardWrite;
    ScopedGlobalFree memory{hooks.globalFree};
    const auto bytes = (text.size() + 1) * sizeof(wchar_t);
    if (!PrepareClipboardMemory(memory, text.c_str(), bytes, hooks)) {
        return false;
    }

    const auto openClipboard = hooks.openClipboard ? hooks.openClipboard : DefaultOpenClipboard;
    auto closeClipboard = hooks.closeClipboard ? hooks.closeClipboard : DefaultCloseClipboard;
    const auto emptyClipboard = hooks.emptyClipboard ? hooks.emptyClipboard : DefaultEmptyClipboard;
    const auto setClipboardData = hooks.setClipboardData ? hooks.setClipboardData : DefaultSetClipboardData;
    if (ownerWindow_ == nullptr || !openClipboard(ownerWindow_)) {
        return false;
    }

    ScopedClipboardCloser clipboardCloser{std::move(closeClipboard)};
    if (!emptyClipboard()) {
        return false;
    }

    // A publish failure after EmptyClipboard cannot restore the old contents.
    if (!PublishClipboardMemoryFormat(CF_UNICODETEXT, memory, setClipboardData)) {
        return false;
    }

    // Record while the clipboard is still locked, before another app can copy.
    watcher_.TrackInternalClipboardSequence(hooks.sequenceNumber
        ? hooks.sequenceNumber() : ::GetClipboardSequenceNumber());
    return true;
}

bool PasteService::TryWriteImageToClipboard(const HistoryItem& item) const {
    if (!writeImageClipboard_) {
        const auto imagePath = ResolveImagePath(item);
        if (imagePath.empty()) {
            return false;
        }

        const auto loadBitmapFromFile = platformHooks_.imageClipboard.loadBitmapFromFile
            ? platformHooks_.imageClipboard.loadBitmapFromFile
            : DefaultLoadBitmapFromFile;
        const auto deleteBitmap = platformHooks_.imageClipboard.deleteBitmap
            ? platformHooks_.imageClipboard.deleteBitmap
            : DefaultDeleteBitmap;
        const auto bitmap = loadBitmapFromFile(imagePath);
        if (bitmap == nullptr) {
            return false;
        }
        ScopedBitmapDelete bitmapOwner{bitmap, deleteBitmap, true};
        const auto& hooks = platformHooks_.clipboardWrite;
        ScopedGlobalFree fileDrop{hooks.globalFree}, dropEffect{hooks.globalFree}, dib{hooks.globalFree}, png{hooks.globalFree};
        const auto dropEffectFormat = PreferredDropEffectFormat();
        const auto pngFormat = PngClipboardFormat();
        const auto prepare = [&](ScopedGlobalFree& memory, const std::vector<unsigned char>& bytes) {
            // Unavailable formats are optional; an allocation or lock failure is not.
            return bytes.empty() || PrepareClipboardMemory(memory, bytes.data(), bytes.size(), hooks);
        };
        if (!prepare(fileDrop, CreateFileDropBytes(imagePath)) ||
            (dropEffectFormat != 0 && !prepare(dropEffect, CreatePreferredDropEffectBytes())) ||
            !PrepareOptionalDib(dib, bitmap, hooks) ||
            (pngFormat != 0 && !PrepareOptionalPng(png, imagePath, hooks))) {
            return false;
        }

        const auto openClipboard = hooks.openClipboard ? hooks.openClipboard : DefaultOpenClipboard;
        auto closeClipboard = hooks.closeClipboard ? hooks.closeClipboard : DefaultCloseClipboard;
        const auto emptyClipboard = hooks.emptyClipboard ? hooks.emptyClipboard : DefaultEmptyClipboard;
        const auto setClipboardData = hooks.setClipboardData ? hooks.setClipboardData : DefaultSetClipboardData;
        if (ownerWindow_ == nullptr || !openClipboard(ownerWindow_)) {
            return false;
        }
        ScopedClipboardCloser clipboardCloser{std::move(closeClipboard)};
        if (!emptyClipboard()) {
            return false;
        }

        auto publishedAnyFormat = PublishClipboardMemoryFormat(CF_HDROP, fileDrop, setClipboardData);
        if (publishedAnyFormat) {
            (void)PublishClipboardMemoryFormat(dropEffectFormat, dropEffect, setClipboardData);
        }
        if (PublishClipboardMemoryFormat(CF_DIB, dib, setClipboardData)) {
            publishedAnyFormat = true;
        }
        if (PublishClipboardMemoryFormat(pngFormat, png, setClipboardData)) {
            publishedAnyFormat = true;
        }

        if (setClipboardData(CF_BITMAP, bitmap) != nullptr) {
            bitmapOwner.release = false;
            publishedAnyFormat = true;
        }

        if (publishedAnyFormat) {
            watcher_.TrackInternalClipboardSequence(platformHooks_.clipboardWrite.sequenceNumber
                ? platformHooks_.clipboardWrite.sequenceNumber() : ::GetClipboardSequenceNumber());
        }
        return publishedAnyFormat;
    }

    return writeImageClipboard_(item);
}

std::wstring PasteService::ResolveImagePath(const HistoryItem& item) const {
    if (item.imageRelPath.empty()) {
        return {};
    }

    const std::filesystem::path storedPath(item.imageRelPath);
    if (storedPath.is_absolute()) {
        return storedPath.wstring();
    }

    std::wstring storeRoot;
    {
        std::lock_guard<std::mutex> lock(DefaultImageStoreRootMutex());
        storeRoot = DefaultImageStoreRootStorage();
    }
    if (storeRoot.empty()) {
        storeRoot = DataRootLocator::ResolveActiveDataDirectory(
            AppPaths::BootstrapPath(),
            AppPaths::DefaultDataDirectory());
    }
    if (storeRoot.empty()) {
        return {};
    }

    return (std::filesystem::path(storeRoot) / storedPath).wstring();
}

bool PasteService::TryInvokePaste() const {
    if (invokePaste_) {
        return invokePaste_();
    }

    const auto sendInput = platformHooks_.pasteInput.sendInput ? platformHooks_.pasteInput.sendInput : DefaultSendInput;

    std::array<INPUT, 4> inputs{};
    inputs[0].type = INPUT_KEYBOARD;
    inputs[0].ki.wVk = VK_CONTROL;
    inputs[1].type = INPUT_KEYBOARD;
    inputs[1].ki.wVk = static_cast<WORD>('V');
    inputs[2].type = INPUT_KEYBOARD;
    inputs[2].ki.wVk = static_cast<WORD>('V');
    inputs[2].ki.dwFlags = KEYEVENTF_KEYUP;
    inputs[3].type = INPUT_KEYBOARD;
    inputs[3].ki.wVk = VK_CONTROL;
    inputs[3].ki.dwFlags = KEYEVENTF_KEYUP;

    const auto sent = sendInput(static_cast<UINT>(inputs.size()), inputs.data(), sizeof(INPUT));
    if (sent > 0 && sent < inputs.size()) {
        // Only the pressed keys need releasing; never replay V down.
        const UINT firstRelease = sent == 2 ? 2 : 3;
        (void)sendInput(static_cast<UINT>(inputs.size()) - firstRelease, inputs.data() + firstRelease, sizeof(INPUT));
    }
    return sent >= 2;  // V down was queued even if a key release failed.
}

}  // namespace winclipboardx
