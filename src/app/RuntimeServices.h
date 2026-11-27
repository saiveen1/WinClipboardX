#pragma once

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <queue>
#include <string>

#include "app/ClipboardCaptureService.h"
#include "platform/ClipboardWatcher.h"
#include "storage/Database.h"
#include "storage/StorageWorker.h"
#include "storage/ThumbnailWorker.h"

namespace winclipboardx {

struct ClipboardWatcherStartRequest {
    HWND messageWindow = nullptr;
    UINT updateMessage = WM_CLIPBOARDUPDATE;
    ClipboardWatcher::Callback onClipboardChanged;
};

using ClipboardWatcherStartStrategy =
    std::function<bool(ClipboardWatcher& watcher, ClipboardWatcherStartRequest request)>;

// Render only; RuntimeServices owns publication and coordinates it with maintenance.
using ThumbnailRenderer = std::function<std::optional<ClipboardBinaryBuffer>(const ThumbnailRequest&)>;

struct RuntimeServicesOptions {
    std::wstring databasePath;
    ThumbnailRenderer thumbnailGenerateHandler;
    ClipboardWatcher::Callback onClipboardChanged;
    ClipboardCaptureOptions clipboardCapture;
    HWND clipboardMessageWindow = nullptr;
    UINT clipboardUpdateMessage = WM_CLIPBOARDUPDATE;
    ClipboardWatcherStartStrategy startClipboardWatcherStrategy;
    std::function<DWORD()> clipboardSequenceNumber;
    bool backfillWithInjectedRenderer = false;
};

struct RuntimeServicesHooks {
    std::function<std::unique_ptr<Database>(const std::wstring& databasePath)> openDatabase;
    std::function<void(ClipboardWatcher& watcher, ClipboardWatcher::Callback onClipboardChanged)> startClipboardWatcher;
    std::function<void(std::function<void()>)> scheduleClipboardRetry;
    std::function<void()> cancelClipboardRetry;
};

class RuntimeServices {
public:
    explicit RuntimeServices(RuntimeServicesHooks hooks = {});
    ~RuntimeServices();

    bool Start(const RuntimeServicesOptions& options);
    bool StartWithDatabase(std::unique_ptr<Database> database, const RuntimeServicesOptions& options);
    void Stop();
    void SetClipboardChangedObserver(ClipboardWatcher::Callback observer);
    void WaitForThumbnailBackfill();
    void RunDataMaintenance(const std::function<void()>& operation);
    void UpdateCaptureSettings(bool ignoreDuplicates, unsigned int historyLimit);
    bool RouteClipboardWindowMessage(HWND window, UINT message, WPARAM wParam = 0, LPARAM lParam = 0);
    UINT ClipboardCaptureCompletedMessage() const noexcept;

    bool IsStarted() const noexcept;
    bool HasCustomDatabaseOpenHook() const noexcept;
    Database* DatabaseHandle() const noexcept;
    Database* CaptureDatabaseHandle() const noexcept;

    StorageWorker& Storage() noexcept;
    const StorageWorker& Storage() const noexcept;

    ThumbnailWorker& Thumbnails() noexcept;
    const ThumbnailWorker& Thumbnails() const noexcept;

    ClipboardWatcher& Clipboard() noexcept;
    const ClipboardWatcher& Clipboard() const noexcept;

private:
    bool StartInternal(std::unique_ptr<Database> database, const RuntimeServicesOptions& options);
    std::unique_ptr<Database> OpenDatabase(const std::wstring& databasePath) const;
    ClipboardWatcher::Callback BuildClipboardChangedCallback(const RuntimeServicesOptions& options);
    bool StartClipboardWatcher(const RuntimeServicesOptions& options, ClipboardWatcher::Callback onClipboardChanged);
    void DispatchClipboardChangedCallbacks(const ClipboardWatcher::Callback& userCallback, bool contentChanged = true);
    void QueueClipboardChangedCallbacks(HWND messageWindow, ClipboardWatcher::Callback userCallback,
        bool contentChanged = true, std::size_t notifications = 1);
    bool HandleClipboardCaptureCompletedMessage(HWND window, UINT message);
    void RequestThumbnailBackfill();
    void BackfillThumbnails();
    bool ApplyCaptureSettings();
    ClipboardCaptureResult CaptureSnapshot(DWORD retryOnlySequence, DWORD& attemptedSequence, std::uint64_t retryGeneration = 0);
    void RequestClipboardCapture(bool newNotification, std::uint64_t expectedGeneration = 0, DWORD retryOnlySequence = 0);
    void ScheduleClipboardRetry(DWORD sequence, std::uint64_t generation);
    void CancelClipboardRetryLocked();
    static void CALLBACK RetryTimerCallback(PTP_CALLBACK_INSTANCE, void* context, PTP_TIMER);

    RuntimeServicesHooks hooks_;
    std::unique_ptr<Database> database_;
    std::unique_ptr<Database> captureDatabase_;
    std::unique_ptr<Database> thumbnailDatabase_;
    std::unique_ptr<ClipboardCaptureService> clipboardCaptureService_;
    StorageWorker storageWorker_;
    ThumbnailWorker thumbnailWorker_;
    StorageWorker thumbnailBackfillWorker_{1};
    ClipboardWatcher clipboardWatcher_;
    mutable std::mutex callbackMutex_;
    ClipboardWatcher::Callback pendingUserCallback_;
    std::size_t pendingUserNotifications_ = 0;
    bool pendingContentChanged_ = false;
    bool completionPosted_ = false;
    ClipboardWatcher::Callback clipboardChangedObserver_;
    std::mutex captureMutex_;
    std::mutex dataMaintenanceMutex_;
    bool captureRequested_ = false;
    std::size_t pendingCaptureNotifications_ = 0;
    DWORD pendingRetrySequence_ = 0;
    bool captureQueued_ = false;
    DWORD lastCapturedSequence_ = 0;
    std::uint64_t captureGeneration_ = 0;
    unsigned int captureRetries_ = 0;
    PTP_TIMER retryTimer_ = nullptr;
    std::function<void()> pendingRetry_;
    std::function<DWORD()> clipboardSequenceNumber_;
    ClipboardWatcher::Callback captureUserCallback_;
    bool requestedIgnoreDuplicates_ = true;
    unsigned int requestedHistoryLimit_ = 0;
    std::atomic<bool> stopping_{false};
    std::atomic<bool> backfillQueued_{false};
    std::atomic<bool> backfillRequested_{false};
    std::atomic<bool> thumbnailRepairNeeded_{false};
    HWND messageWindow_ = nullptr;
    std::wstring imageStoreRoot_;
    int thumbnailMaxWidth_ = 320;
    int thumbnailMaxHeight_ = 180;
    ThumbnailRenderer thumbnailGenerateHandler_;
    bool started_ = false;
};

}  // namespace winclipboardx
