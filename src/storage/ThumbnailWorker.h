#pragma once

#include "storage/StorageWorker.h"

#include <functional>
#include <mutex>
#include <set>
#include <string>
#include <vector>

namespace winclipboardx {

struct PreviewMetrics {
    int width = 0;
    int height = 0;
};

struct ThumbnailRequest {
    std::wstring originalAbsPath;
    std::wstring thumbAbsPath;
    std::vector<unsigned char> sourcePng;
    int maxWidth = 0;
    int maxHeight = 0;
};

class ThumbnailWorker {
public:
    using GenerateHandler = std::function<void(const ThumbnailRequest&)>;

    ThumbnailWorker() = default;
    explicit ThumbnailWorker(GenerateHandler generateHandler);
    ~ThumbnailWorker();

    static std::wstring ThumbPathForTest(const std::wstring& originalRelPath);
    static std::wstring CachePathForImage(const std::wstring& originalPath);
    static PreviewMetrics ClampForPreview(int sourceWidth, int sourceHeight, int maxWidth, int maxHeight);

    void Start();
    void Stop(bool discardPending = false);
    void WaitForIdle();
    void SetGenerateHandler(GenerateHandler generateHandler);
    bool IsRunning() const;
    std::size_t PendingRequests() const;
    void QueueGenerate(
        const std::wstring& originalAbsPath,
        const std::wstring& thumbAbsPath,
        std::vector<unsigned char> sourcePng = {},
        int maxWidth = 0,
        int maxHeight = 0);

private:
    void ProcessRequest(ThumbnailRequest request, GenerateHandler generateHandler);

    StorageWorker worker_{64};
    mutable std::mutex mutex_;
    GenerateHandler generateHandler_;
    std::size_t pendingRequests_ = 0;
    std::size_t pendingSourceBytes_ = 0;
    std::set<std::wstring> pendingPaths_;
};

}  // namespace winclipboardx
