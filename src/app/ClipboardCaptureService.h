#pragma once

#include <functional>
#include <optional>
#include <string>
#include <vector>

#include <windows.h>

#include "storage/Database.h"
#include "storage/HistoryRepository.h"

namespace winclipboardx {

using ClipboardTextProvider = std::function<std::optional<std::wstring>()>;
using ClipboardBinaryBuffer = std::vector<unsigned char>;
using ClipboardCaptureIgnorePredicate = std::function<bool(const std::wstring& dedupKey)>;
struct ClipboardImageContent {
    std::wstring imageRelPath;
    std::wstring thumbRelPath;
    std::wstring dedupKey;
};
using ClipboardImageProvider = std::function<std::optional<ClipboardImageContent>()>;
using ClipboardTimestampProvider = std::function<long long()>;
using ClipboardThumbnailQueue = std::function<void(
    const std::wstring& originalAbsPath,
    const std::wstring& thumbAbsPath,
    const ClipboardBinaryBuffer& sourcePng,
    int maxWidth,
    int maxHeight)>;

struct ClipboardReadApiHooks {
    std::function<bool(HWND ownerWindow)> openClipboard;
    std::function<bool()> closeClipboard;
    std::function<bool(UINT format)> isFormatAvailable;
    std::function<HANDLE(UINT format)> getClipboardData;
    std::function<const wchar_t*(HANDLE handle)> lockClipboardData;
    std::function<void(HANDLE handle)> unlockClipboardData;
    std::function<SIZE_T(HANDLE handle)> clipboardDataSize;
};

using ClipboardThumbnailCodec = std::function<std::optional<ClipboardBinaryBuffer>(
    const ClipboardBinaryBuffer& sourcePng, int maxWidth, int maxHeight)>;

struct ClipboardImageCodecApiHooks {
    std::function<std::optional<ClipboardBinaryBuffer>(HANDLE bitmapHandle)> encodeBitmapToPng;
    ClipboardThumbnailCodec createThumbnailPng;
};

struct ClipboardCaptureOptions {
    ClipboardTextProvider readText;
    ClipboardImageProvider readImage;
    ClipboardReadApiHooks clipboardReadApi;
    ClipboardImageCodecApiHooks clipboardImageCodec;
    ClipboardTimestampProvider now;
    ClipboardCaptureIgnorePredicate ignoreTextDedupKey;
    ClipboardCaptureIgnorePredicate ignoreImageDedupKey;
    ClipboardThumbnailQueue queueThumbnailGeneration;
    std::wstring imageStoreRoot;
    int imageThumbnailMaxWidth = 320;
    int imageThumbnailMaxHeight = 180;
    unsigned int recentDuplicateWindow = 100;
    bool replaceRecentDuplicates = true;
    unsigned int historyLimit = 0;
};

struct ClipboardCaptureResult {
    bool inserted = false;
    bool replacedRecentDuplicate = false;
    long long historyId = 0;
    bool updatedExisting = false;
    bool retryable = false;
    bool ignoredInternalWrite = false;
    bool Changed() const noexcept { return inserted || updatedExisting; }
};

class ClipboardCaptureService {
public:
    ClipboardCaptureService(Database& database, ClipboardCaptureOptions options = {});

    // Called while the native clipboard is still open, after copying its data.
    ClipboardCaptureResult CaptureCurrent(const std::function<bool()>& acceptSnapshot = {});
    ClipboardCaptureResult CaptureCurrentText();
    ClipboardCaptureResult CaptureCurrentImage();
    ClipboardCaptureResult IngestText(const std::wstring& text, long long timestamp);
    ClipboardCaptureResult IngestImage(const ClipboardImageContent& image, long long timestamp);
    bool UpdateCaptureSettings(bool replaceRecentDuplicates, unsigned int historyLimit);
    static std::optional<ClipboardBinaryBuffer> CreateThumbnailPng(
        const ClipboardBinaryBuffer& sourcePng, int maxWidth, int maxHeight);
    static std::optional<ClipboardBinaryBuffer> CreateThumbnailPngFromFile(
        const std::wstring& path, int maxWidth, int maxHeight, const ClipboardThumbnailCodec& codec = {});

private:
    long long ResolveTimestamp() const;
    ClipboardCaptureResult Capture(bool wantText, bool wantImage, const std::function<bool()>& acceptSnapshot);

    ClipboardCaptureOptions options_;
    Database& database_;
    HistoryRepository history_;
};

}  // namespace winclipboardx
