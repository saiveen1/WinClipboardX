#pragma once

#include "platform/ClipboardWatcher.h"
#include "storage/HistoryRepository.h"

#include <functional>

namespace winclipboardx {

class PasteService {
public:
    using WriteClipboardHandler = std::function<bool(const HistoryItem&)>;
    using WriteImageClipboardHandler = std::function<bool(const HistoryItem&)>;
    using InvokePasteHandler = std::function<bool()>;

    struct ClipboardWriteApiHooks {
        std::function<bool(HWND ownerWindow)> openClipboard;
        std::function<bool()> closeClipboard;
        std::function<bool()> emptyClipboard;
        std::function<HGLOBAL(UINT flags, SIZE_T bytes)> globalAlloc;
        std::function<void*(HGLOBAL handle)> globalLock;
        std::function<bool(HGLOBAL handle)> globalUnlock;
        std::function<HANDLE(UINT format, HGLOBAL handle)> setClipboardData;
        std::function<void(HGLOBAL handle)> globalFree;
        std::function<DWORD()> sequenceNumber;
    };

    struct PasteInputApiHooks {
        std::function<UINT(UINT count, const INPUT* inputs, int inputSize)> sendInput;
    };

    struct ClipboardImageApiHooks {
        std::function<HBITMAP(const std::wstring& imagePath)> loadBitmapFromFile;
        std::function<void(HBITMAP bitmap)> deleteBitmap;
    };

    struct PlatformHooks {
        ClipboardWriteApiHooks clipboardWrite;
        ClipboardImageApiHooks imageClipboard;
        PasteInputApiHooks pasteInput;
    };

    PasteService(HistoryRepository& history, ClipboardWatcher& watcher, HWND ownerWindow, PlatformHooks hooks = {});
    PasteService(
        HistoryRepository& history,
        ClipboardWatcher& watcher,
        WriteClipboardHandler writeClipboard = {},
        InvokePasteHandler invokePaste = {},
        WriteImageClipboardHandler writeImageClipboard = {},
        PlatformHooks platformHooks = {});

    static void SetDefaultImageStoreRoot(std::wstring root);

    // Reports whether paste was sent; history statistics are best effort.
    bool PasteHistoryItem(long long id, bool moveToTop, long long now);
    bool PasteFavoriteItem(FavoriteItem item);

private:
    bool TryWriteHistoryItemToClipboard(const HistoryItem& item) const;
    bool TryWriteTextToClipboard(const std::wstring& text) const;
    bool TryWriteImageToClipboard(const HistoryItem& item) const;
    std::wstring ResolveImagePath(const HistoryItem& item) const;
    bool TryInvokePaste() const;

    HistoryRepository& history_;
    ClipboardWatcher& watcher_;
    HWND ownerWindow_;
    WriteClipboardHandler writeClipboard_;
    InvokePasteHandler invokePaste_;
    WriteImageClipboardHandler writeImageClipboard_;
    PlatformHooks platformHooks_;
};

}  // namespace winclipboardx
