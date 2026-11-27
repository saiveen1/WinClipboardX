#include "storage/ThumbnailWorker.h"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <stdexcept>
#include <utility>

namespace winclipboardx {

ThumbnailWorker::ThumbnailWorker(GenerateHandler generateHandler) : generateHandler_(std::move(generateHandler)) {}

ThumbnailWorker::~ThumbnailWorker() {
    // Jobs capture this, so join before the bookkeeping and mutex are destroyed.
    Stop(true);
}

std::wstring ThumbnailWorker::ThumbPathForTest(const std::wstring& originalRelPath) {
    std::wstring mapped = originalRelPath;
    std::replace(mapped.begin(), mapped.end(), L'/', L'\\');

    constexpr wchar_t originalSegment[] = L"\\original\\";
    constexpr wchar_t thumbsSegment[] = L"\\thumbs\\";
    const auto segmentPos = mapped.find(originalSegment);
    if (segmentPos != std::wstring::npos) {
        mapped.replace(segmentPos, std::size(originalSegment) - 1, thumbsSegment);
        return mapped;
    }

    constexpr wchar_t originalPrefix[] = L"original\\";
    constexpr wchar_t thumbsPrefix[] = L"thumbs\\";
    if (mapped.compare(0, std::size(originalPrefix) - 1, originalPrefix) == 0) {
        mapped.replace(0, std::size(originalPrefix) - 1, thumbsPrefix);
    }

    return mapped;
}

std::wstring ThumbnailWorker::CachePathForImage(const std::wstring& originalPath) {
    const auto normalized = std::filesystem::path(originalPath).lexically_normal();
    const auto mapped = ThumbPathForTest(normalized.wstring());
    if (!normalized.is_absolute() && mapped != normalized.wstring()) {
        return mapped;
    }
    // Imported/older images may live outside images/original. Keep the derived
    // cache in the active data root without overwriting the original file.
    unsigned long long fingerprint = 1469598103934665603ull;
    for (const auto ch : normalized.generic_wstring()) {
        fingerprint ^= static_cast<unsigned long long>(ch);
        fingerprint *= 1099511628211ull;
    }
    return (std::filesystem::path(L"images") / L"thumbs" /
        (L"legacy-" + std::to_wstring(fingerprint) + L".png")).wstring();
}

PreviewMetrics ThumbnailWorker::ClampForPreview(int sourceWidth, int sourceHeight, int maxWidth, int maxHeight) {
    if (sourceWidth <= 0 || sourceHeight <= 0 || maxWidth <= 0 || maxHeight <= 0) {
        return {};
    }

    const auto widthScale = static_cast<double>(maxWidth) / static_cast<double>(sourceWidth);
    const auto heightScale = static_cast<double>(maxHeight) / static_cast<double>(sourceHeight);
    const auto scale = std::min(1.0, std::min(widthScale, heightScale));

    return {
        std::clamp(static_cast<int>(std::lround(static_cast<double>(sourceWidth) * scale)), 1, maxWidth),
        std::clamp(static_cast<int>(std::lround(static_cast<double>(sourceHeight) * scale)), 1, maxHeight),
    };
}

void ThumbnailWorker::Start() {
    worker_.Start();
}

void ThumbnailWorker::Stop(const bool discardPending) {
    worker_.Stop(discardPending);
    std::lock_guard<std::mutex> lock(mutex_);
    pendingRequests_ = 0;
    pendingSourceBytes_ = 0;
    pendingPaths_.clear();
}

void ThumbnailWorker::WaitForIdle() {
    worker_.WaitForIdle();
}

void ThumbnailWorker::SetGenerateHandler(GenerateHandler generateHandler) {
    std::lock_guard<std::mutex> lock(mutex_);
    generateHandler_ = std::move(generateHandler);
}

bool ThumbnailWorker::IsRunning() const {
    return worker_.Snapshot().running;
}

std::size_t ThumbnailWorker::PendingRequests() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return pendingRequests_;
}

void ThumbnailWorker::QueueGenerate(
    const std::wstring& originalAbsPath,
    const std::wstring& thumbAbsPath,
    std::vector<unsigned char> sourcePng,
    const int maxWidth,
    const int maxHeight) {
    if (originalAbsPath.empty() || thumbAbsPath.empty()) {
        throw std::invalid_argument("ThumbnailWorker requires non-empty source and target paths");
    }

    GenerateHandler generateHandler;
    const auto sourceBytes = sourcePng.size();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (pendingPaths_.count(thumbAbsPath) != 0) {
            return;
        }
        constexpr std::size_t maxPendingBytes = 64U * 1024U * 1024U;
        if (sourceBytes > maxPendingBytes || pendingSourceBytes_ > maxPendingBytes - sourceBytes) {
            throw std::overflow_error("Thumbnail source queue is full");
        }
        pendingPaths_.insert(thumbAbsPath);
        pendingSourceBytes_ += sourceBytes;
        ++pendingRequests_;
        generateHandler = generateHandler_;
    }

    try {
        worker_.Post([this, request = ThumbnailRequest{originalAbsPath, thumbAbsPath, std::move(sourcePng), maxWidth, maxHeight},
                      generateHandler = std::move(generateHandler)]() mutable {
            ProcessRequest(std::move(request), std::move(generateHandler));
        });
    } catch (...) {
        std::lock_guard<std::mutex> lock(mutex_);
        pendingPaths_.erase(thumbAbsPath);
        pendingSourceBytes_ -= sourceBytes;
        if (pendingRequests_ > 0) {
            --pendingRequests_;
        }
        throw;
    }
}

void ThumbnailWorker::ProcessRequest(ThumbnailRequest request, GenerateHandler generateHandler) {
    {
        // Coalesce queued requests only. A capture arriving after this job's
        // publication check may be the first owner after a concurrent clear.
        std::lock_guard<std::mutex> lock(mutex_);
        pendingPaths_.erase(request.thumbAbsPath);
    }
    try {
        if (generateHandler) {
            generateHandler(request);
        }
    } catch (...) {
    }

    std::lock_guard<std::mutex> lock(mutex_);
    pendingSourceBytes_ -= request.sourcePng.size();
    if (pendingRequests_ > 0) {
        --pendingRequests_;
    }
}

}  // namespace winclipboardx
