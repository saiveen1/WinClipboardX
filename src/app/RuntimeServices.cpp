#include "app/RuntimeServices.h"

#include "core/PasteService.h"

#include <filesystem>
#include <fstream>
#include <limits>
#include <stdexcept>
#include <vector>
#include <utility>

namespace winclipboardx {
namespace {

UINT ClipboardCaptureCompletedMessageId() {
    static const UINT message = ::RegisterWindowMessageW(L"WinClipboardX.RuntimeServices.ClipboardCaptureCompleted");
    return message;
}

bool HasInjectedClipboardReadApi(const ClipboardReadApiHooks& hooks) {
    return static_cast<bool>(hooks.openClipboard) ||
        static_cast<bool>(hooks.closeClipboard) ||
        static_cast<bool>(hooks.isFormatAvailable) ||
        static_cast<bool>(hooks.getClipboardData) ||
        static_cast<bool>(hooks.lockClipboardData) ||
        static_cast<bool>(hooks.unlockClipboardData) ||
        static_cast<bool>(hooks.clipboardDataSize);
}

bool HasInjectedClipboardImageCodec(const ClipboardImageCodecApiHooks& hooks) {
    return static_cast<bool>(hooks.encodeBitmapToPng) ||
        static_cast<bool>(hooks.createThumbnailPng);
}

std::wstring ResolveImageStoreRoot(const RuntimeServicesOptions& options) {
    if (!options.clipboardCapture.imageStoreRoot.empty()) {
        return options.clipboardCapture.imageStoreRoot;
    }

    const auto databasePath = std::filesystem::path(options.databasePath);
    if (databasePath.has_parent_path()) {
        return databasePath.parent_path().wstring();
    }

    return std::filesystem::path(L".").wstring();
}

bool ShouldStartClipboardCapture(const RuntimeServicesOptions& options, const ClipboardCaptureOptions& captureOptions) {
    return static_cast<bool>(captureOptions.readText) ||
        static_cast<bool>(captureOptions.readImage) ||
        HasInjectedClipboardReadApi(captureOptions.clipboardReadApi) ||
        HasInjectedClipboardImageCodec(captureOptions.clipboardImageCodec) ||
        !static_cast<bool>(options.onClipboardChanged);
}

bool WriteBinaryFile(const std::filesystem::path& path, const ClipboardBinaryBuffer& bytes) {
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    if (ec) {
        return false;
    }

    auto temporaryPath = path;
    temporaryPath += L".tmp-" + std::to_wstring(::GetCurrentThreadId());
    std::ofstream stream(temporaryPath, std::ios::binary | std::ios::trunc);
    if (!stream) {
        return false;
    }

    if (!bytes.empty()) {
        stream.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    }
    stream.close();
    if (!stream || ::MoveFileExW(temporaryPath.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING) == FALSE) {
        std::filesystem::remove(temporaryPath, ec);
        return false;
    }
    return true;
}

bool FileHasBytes(const std::filesystem::path& path) {
    std::error_code error;
    return std::filesystem::is_regular_file(path, error) && !error &&
        std::filesystem::file_size(path, error) > 0 && !error;
}

ClipboardBinaryBuffer ReadBinaryFile(const std::filesystem::path& path) {
    // A renderer must not prevent authorized cleanup from deleting an unreferenced source.
    const auto raw = ::CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (raw == INVALID_HANDLE_VALUE) return {};
    const std::unique_ptr<void, decltype(&::CloseHandle)> file(raw, ::CloseHandle);
    LARGE_INTEGER size{};
    if (!::GetFileSizeEx(raw, &size) || size.QuadPart <= 0 || size.QuadPart > 256LL * 1024 * 1024) return {};
    ClipboardBinaryBuffer bytes(static_cast<std::size_t>(size.QuadPart));
    DWORD read = 0;
    if (!::ReadFile(raw, bytes.data(), static_cast<DWORD>(bytes.size()), &read, nullptr) || read != bytes.size()) return {};
    return bytes;
}

ThumbnailRenderer ResolveThumbnailGenerateHandler(const RuntimeServicesOptions& options) {
    if (options.thumbnailGenerateHandler) {
        return options.thumbnailGenerateHandler;
    }

    const auto createThumbnailPng = options.clipboardCapture.clipboardImageCodec.createThumbnailPng
        ? options.clipboardCapture.clipboardImageCodec.createThumbnailPng
        : ClipboardCaptureService::CreateThumbnailPng;

    return [createThumbnailPng](const ThumbnailRequest& request) -> std::optional<ClipboardBinaryBuffer> {
        ClipboardBinaryBuffer fileBytes;
        const auto* sourcePng = &request.sourcePng;
        if (sourcePng->empty()) {
            fileBytes = ReadBinaryFile(request.originalAbsPath);
            sourcePng = &fileBytes;
        }
        if (sourcePng->empty()) {
            return std::nullopt;
        }

        return createThumbnailPng(*sourcePng, request.maxWidth, request.maxHeight);
    };
}

}  // namespace

RuntimeServices::RuntimeServices(RuntimeServicesHooks hooks)
    : hooks_(std::move(hooks)) {}

RuntimeServices::~RuntimeServices() {
    Stop();
}

bool RuntimeServices::Start(const RuntimeServicesOptions& options) {
    return StartInternal(nullptr, options);
}

bool RuntimeServices::StartWithDatabase(std::unique_ptr<Database> database, const RuntimeServicesOptions& options) {
    return StartInternal(std::move(database), options);
}

bool RuntimeServices::StartInternal(std::unique_ptr<Database> database, const RuntimeServicesOptions& options) {
    if (started_) {
        return true;
    }

    if (database == nullptr && options.databasePath.empty()) {
        return false;
    }

    try {
        stopping_ = false;
        if (!hooks_.scheduleClipboardRetry) {
            retryTimer_ = ::CreateThreadpoolTimer(RetryTimerCallback, this, nullptr);
            if (!retryTimer_) throw std::runtime_error("Unable to create clipboard retry timer");
        }
        messageWindow_ = options.clipboardMessageWindow;
        database_ = std::move(database);
        if (!database_) {
            database_ = OpenDatabase(options.databasePath);
        }
        if (!database_) {
            throw std::runtime_error("RuntimeServices requires an open database");
        }
        DatabaseOpenOptions connectionOptions;
        connectionOptions.ensureSchema = false;
        captureDatabase_ = database_->Clone(connectionOptions);
        if (!captureDatabase_) {
            throw std::runtime_error("RuntimeServices requires a dedicated capture database connection");
        }

        auto captureOptions = options.clipboardCapture;
        requestedIgnoreDuplicates_ = captureOptions.replaceRecentDuplicates;
        requestedHistoryLimit_ = captureOptions.historyLimit;
        captureOptions.imageStoreRoot = ResolveImageStoreRoot(options);
        imageStoreRoot_ = captureOptions.imageStoreRoot;
        thumbnailMaxWidth_ = captureOptions.imageThumbnailMaxWidth;
        thumbnailMaxHeight_ = captureOptions.imageThumbnailMaxHeight;
        captureOptions.ignoreTextDedupKey = [this](const std::wstring& dedupKey) {
            return clipboardWatcher_.ConsumeIgnoredTextCapture(dedupKey);
        };
        captureOptions.ignoreImageDedupKey = [this](const std::wstring& dedupKey) {
            return clipboardWatcher_.ConsumeIgnoredImageCapture(dedupKey);
        };
        PasteService::SetDefaultImageStoreRoot(captureOptions.imageStoreRoot);

        storageWorker_.Start();
        thumbnailGenerateHandler_ = ResolveThumbnailGenerateHandler(options);
        thumbnailWorker_.SetGenerateHandler([this](const ThumbnailRequest& request) {
            if (FileHasBytes(request.thumbAbsPath)) return;
            const auto bytes = thumbnailGenerateHandler_(request);
            if (!bytes || bytes->empty()) return;
            bool published = false;
            RunDataMaintenance([&] {
                if (stopping_ || !FileHasBytes(request.originalAbsPath) || FileHasBytes(request.thumbAbsPath)) return;
                const auto relative = [this](const std::wstring& path) {
                    return std::filesystem::path(path).lexically_relative(imageStoreRoot_).wstring();
                };
                auto owner = captureDatabase_->Prepare(
                    L"SELECT 1 FROM history_items WHERE item_kind='image' AND image_rel_path=?1 AND thumb_rel_path=?2 "
                    L"UNION ALL SELECT 1 FROM favorites WHERE item_kind='image' AND image_rel_path=?1 AND thumb_rel_path=?2 LIMIT 1");
                owner.Bind(1, relative(request.originalAbsPath));
                owner.Bind(2, relative(request.thumbAbsPath));
                if (owner.Step()) published = WriteBinaryFile(request.thumbAbsPath, *bytes);
            });
            if (published && messageWindow_ != nullptr) {
                QueueClipboardChangedCallbacks(messageWindow_, {}, true);
            }
        });
        thumbnailWorker_.Start();
        // Backfill has its own connection/lane, so decoding old images never
        // queues ahead of new clipboard captures or runs on the UI thread.
        thumbnailDatabase_ = database_->Clone(connectionOptions);
        thumbnailBackfillWorker_.Start();
        const bool retainThumbnailBytes = static_cast<bool>(options.thumbnailGenerateHandler) ||
            static_cast<bool>(options.clipboardCapture.clipboardImageCodec.createThumbnailPng);
        captureOptions.queueThumbnailGeneration =
            [this, retainThumbnailBytes](
                const std::wstring& originalAbsPath,
                const std::wstring& thumbAbsPath,
                const ClipboardBinaryBuffer& sourcePng,
                const int maxWidth,
                const int maxHeight) {
                try {
                    thumbnailWorker_.QueueGenerate(originalAbsPath, thumbAbsPath,
                        retainThumbnailBytes ? sourcePng : ClipboardBinaryBuffer{}, maxWidth, maxHeight);
                } catch (...) {
                    // Capture the original even if the bounded cache queue is
                    // full. Repair the thumbnail after the history row exists.
                    thumbnailRepairNeeded_ = true;
                }
            };
        if (ShouldStartClipboardCapture(options, captureOptions)) {
            clipboardCaptureService_ =
                std::make_unique<ClipboardCaptureService>(*captureDatabase_, std::move(captureOptions));
        }

        auto onClipboardChanged = BuildClipboardChangedCallback(options);
        if (onClipboardChanged && !StartClipboardWatcher(options, std::move(onClipboardChanged))) {
            throw std::runtime_error("RuntimeServices failed to start clipboard watcher");
        }
        started_ = true;
        const bool injectedRenderer = options.thumbnailGenerateHandler ||
            HasInjectedClipboardImageCodec(options.clipboardCapture.clipboardImageCodec);
        if (!database_->UsesUriLocation() && (!injectedRenderer || options.backfillWithInjectedRenderer)) {
            RequestThumbnailBackfill();
        }
        return true;
    } catch (...) {
        Stop();
        return false;
    }
}

void RuntimeServices::Stop() {
    stopping_ = true;
    clipboardWatcher_.Stop();
    {
        std::lock_guard<std::mutex> lock(captureMutex_);
        ++captureGeneration_;
        CancelClipboardRetryLocked();
    }
    if (retryTimer_) ::WaitForThreadpoolTimerCallbacks(retryTimer_, TRUE);
    // Stop producers before their thumbnail consumer. Discard queued optional
    // work; the current capture finishes before its database is closed.
    storageWorker_.Stop(true);
    if (retryTimer_) {
        ::CloseThreadpoolTimer(retryTimer_);
        retryTimer_ = nullptr;
    }
    thumbnailBackfillWorker_.Stop(true);
    thumbnailWorker_.Stop(true);
    clipboardCaptureService_.reset();
    PasteService::SetDefaultImageStoreRoot(L"");
    captureDatabase_.reset();
    thumbnailDatabase_.reset();
    database_.reset();
    {
        std::lock_guard<std::mutex> lock(callbackMutex_);
        pendingUserCallback_ = {};
        pendingUserNotifications_ = 0;
        pendingContentChanged_ = false;
        completionPosted_ = false;
        clipboardChangedObserver_ = {};
    }
    {
        std::lock_guard<std::mutex> lock(captureMutex_);
        captureRequested_ = false;
        pendingCaptureNotifications_ = 0;
        captureQueued_ = false;
        lastCapturedSequence_ = 0;
    }
    backfillQueued_ = false;
    backfillRequested_ = false;
    thumbnailRepairNeeded_ = false;
    thumbnailGenerateHandler_ = {};
    started_ = false;
}

void RuntimeServices::SetClipboardChangedObserver(ClipboardWatcher::Callback observer) {
    std::lock_guard<std::mutex> lock(callbackMutex_);
    clipboardChangedObserver_ = std::move(observer);
}

bool RuntimeServices::RouteClipboardWindowMessage(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    if (HandleClipboardCaptureCompletedMessage(window, message)) {
        return true;
    }

    return clipboardWatcher_.RouteWindowMessage(window, message, wParam, lParam);
}

UINT RuntimeServices::ClipboardCaptureCompletedMessage() const noexcept {
    return ClipboardCaptureCompletedMessageId();
}

bool RuntimeServices::IsStarted() const noexcept {
    return started_;
}

bool RuntimeServices::HasCustomDatabaseOpenHook() const noexcept {
    return static_cast<bool>(hooks_.openDatabase);
}

Database* RuntimeServices::DatabaseHandle() const noexcept {
    return database_.get();
}

Database* RuntimeServices::CaptureDatabaseHandle() const noexcept {
    return captureDatabase_.get();
}

StorageWorker& RuntimeServices::Storage() noexcept {
    return storageWorker_;
}

const StorageWorker& RuntimeServices::Storage() const noexcept {
    return storageWorker_;
}

ThumbnailWorker& RuntimeServices::Thumbnails() noexcept {
    return thumbnailWorker_;
}

const ThumbnailWorker& RuntimeServices::Thumbnails() const noexcept {
    return thumbnailWorker_;
}

ClipboardWatcher& RuntimeServices::Clipboard() noexcept {
    return clipboardWatcher_;
}

const ClipboardWatcher& RuntimeServices::Clipboard() const noexcept {
    return clipboardWatcher_;
}

std::unique_ptr<Database> RuntimeServices::OpenDatabase(const std::wstring& databasePath) const {
    if (hooks_.openDatabase) {
        return hooks_.openDatabase(databasePath);
    }

    return Database::OpenFile(databasePath);
}

ClipboardWatcher::Callback RuntimeServices::BuildClipboardChangedCallback(const RuntimeServicesOptions& options) {
    if (!clipboardCaptureService_ && !options.onClipboardChanged) {
        return {};
    }

    captureUserCallback_ = options.onClipboardChanged;
    const bool useClipboardSequence = !options.clipboardCapture.readText && !options.clipboardCapture.readImage &&
        !HasInjectedClipboardReadApi(options.clipboardCapture.clipboardReadApi) &&
        !HasInjectedClipboardImageCodec(options.clipboardCapture.clipboardImageCodec);
    clipboardSequenceNumber_ = options.clipboardSequenceNumber;
    if (!clipboardSequenceNumber_) {
        clipboardSequenceNumber_ = useClipboardSequence ? std::function<DWORD()>([] { return ::GetClipboardSequenceNumber(); })
                                                      : std::function<DWORD()>([] { return DWORD{0}; });
    }
    clipboardWatcher_.SetSequenceNumberProvider(clipboardSequenceNumber_);
    return [this] { RequestClipboardCapture(true); };
}

ClipboardCaptureResult RuntimeServices::CaptureSnapshot(const DWORD retryOnlySequence, DWORD& attemptedSequence,
    const std::uint64_t retryGeneration) {
    // The pre-open number is a scheduling hint, never the sequence we consume.
    attemptedSequence = clipboardSequenceNumber_();
    auto eligible = [&](DWORD sequence) {
        if (retryGeneration) {
            std::lock_guard<std::mutex> lock(captureMutex_);
            if (retryGeneration != captureGeneration_) return false;
        }
        return (!retryOnlySequence || retryOnlySequence == sequence) &&
            (!sequence || sequence != lastCapturedSequence_) && !clipboardWatcher_.IsInternalClipboardSequence(sequence);
    };
    if (!eligible(attemptedSequence)) return {};
    DWORD snapshotSequence = 0;
    auto result = clipboardCaptureService_->CaptureCurrent([&] {
        snapshotSequence = clipboardSequenceNumber_();
        return eligible(snapshotSequence);
    });
    if (result.Changed() || result.ignoredInternalWrite) lastCapturedSequence_ = snapshotSequence;
    return result;
}

void RuntimeServices::RequestClipboardCapture(const bool newNotification, const std::uint64_t expectedGeneration,
    const DWORD retryOnlySequence) {
    const auto userCallback = captureUserCallback_;
        if (stopping_) {
            return;
        }
        if (!clipboardCaptureService_) {
            DispatchClipboardChangedCallbacks(userCallback);
            return;
        }
        if (!clipboardWatcher_.UsesMessageWindow()) {
            ClipboardCaptureResult result;
            bool settingsChanged = false;
            RunDataMaintenance([&] {
                settingsChanged = ApplyCaptureSettings();
                DWORD attempt = 0;
                result = CaptureSnapshot(0, attempt);
            });
            DispatchClipboardChangedCallbacks(userCallback, result.Changed() || settingsChanged);
            if (thumbnailRepairNeeded_.exchange(false)) {
                RequestThumbnailBackfill();
            }
            return;
        }

        {
            std::lock_guard<std::mutex> lock(captureMutex_);
            if (stopping_ || (!newNotification && captureGeneration_ != expectedGeneration)) return;
            if (newNotification) {
                ++captureGeneration_;
                captureRetries_ = 0;
                CancelClipboardRetryLocked();
            }
            captureRequested_ = true;
            pendingRetrySequence_ = retryOnlySequence;
            if (newNotification) ++pendingCaptureNotifications_;
            if (captureQueued_) {
                return;
            }
            captureQueued_ = true;
        }
        const auto messageWindow = clipboardWatcher_.MessageWindow();
        const bool queued = storageWorker_.TryPost([this, userCallback, messageWindow] {
            for (;;) {
                std::size_t notifications = 0;
                std::uint64_t generation = 0;
                DWORD retrySequence = 0;
                {
                    std::lock_guard<std::mutex> lock(captureMutex_);
                    if (stopping_ || !captureRequested_) {
                        captureQueued_ = false;
                        return;
                    }
                    captureRequested_ = false;
                    notifications = std::exchange(pendingCaptureNotifications_, 0);
                    generation = captureGeneration_;
                    retrySequence = pendingRetrySequence_;
                }
                try {
                    ClipboardCaptureResult result;
                    bool settingsChanged = false;
                    DWORD attempt = 0;
                    RunDataMaintenance([&] {
                        settingsChanged = ApplyCaptureSettings();
                        result = CaptureSnapshot(retrySequence, attempt, notifications ? 0 : generation);
                    });
                    if (result.retryable) ScheduleClipboardRetry(attempt, generation);
                    QueueClipboardChangedCallbacks(messageWindow, userCallback, result.Changed() || settingsChanged, notifications);
                    if (thumbnailRepairNeeded_.exchange(false)) {
                        RequestThumbnailBackfill();
                    }
                } catch (...) {
                    ::OutputDebugStringW(L"WinClipboardX: clipboard capture failed.\n");
                }
            }
        });
        if (!queued) {
            std::lock_guard<std::mutex> lock(captureMutex_);
            captureQueued_ = false;
        }
}

void RuntimeServices::CancelClipboardRetryLocked() {
    pendingRetry_ = {};
    if (hooks_.cancelClipboardRetry) hooks_.cancelClipboardRetry();
    if (retryTimer_) ::SetThreadpoolTimer(retryTimer_, nullptr, 0, 0);
}

void RuntimeServices::ScheduleClipboardRetry(const DWORD sequence, const std::uint64_t generation) {
    std::lock_guard<std::mutex> lock(captureMutex_);
    if (stopping_ || generation != captureGeneration_ || captureRetries_ >= 4) return;
    ++captureRetries_;
    auto callback = [this, sequence, generation] {
        if (stopping_ || (sequence != 0 && clipboardSequenceNumber_() != sequence)) return;
        RequestClipboardCapture(false, generation, sequence);
    };
    if (hooks_.scheduleClipboardRetry) {
        hooks_.scheduleClipboardRetry(std::move(callback));
    } else if (retryTimer_) {
        pendingRetry_ = std::move(callback);
        // Relative timer due time, in 100 ns units. No capture worker sleeps.
        ULARGE_INTEGER due{};
        due.QuadPart = static_cast<ULONGLONG>(-250000LL);
        FILETIME time{due.LowPart, due.HighPart};
        ::SetThreadpoolTimer(retryTimer_, &time, 0, 0);
    }
}

void CALLBACK RuntimeServices::RetryTimerCallback(PTP_CALLBACK_INSTANCE, void* context, PTP_TIMER) {
    auto* runtime = static_cast<RuntimeServices*>(context);
    std::function<void()> callback;
    {
        std::lock_guard<std::mutex> lock(runtime->captureMutex_);
        callback = std::move(runtime->pendingRetry_);
    }
    if (callback) callback();
}

bool RuntimeServices::StartClipboardWatcher(
    const RuntimeServicesOptions& options,
    ClipboardWatcher::Callback onClipboardChanged) {
    ClipboardWatcherStartRequest request;
    request.messageWindow = options.clipboardMessageWindow;
    request.updateMessage = options.clipboardUpdateMessage == 0 ? WM_CLIPBOARDUPDATE : options.clipboardUpdateMessage;
    request.onClipboardChanged = std::move(onClipboardChanged);

    if (options.startClipboardWatcherStrategy) {
        return options.startClipboardWatcherStrategy(clipboardWatcher_, std::move(request));
    }

    if (request.messageWindow != nullptr) {
        return clipboardWatcher_.StartMessageWindow(
            request.messageWindow,
            std::move(request.onClipboardChanged),
            request.updateMessage);
    }

    if (hooks_.startClipboardWatcher) {
        hooks_.startClipboardWatcher(clipboardWatcher_, std::move(request.onClipboardChanged));
        return true;
    }

    return true;
}

void RuntimeServices::DispatchClipboardChangedCallbacks(
    const ClipboardWatcher::Callback& userCallback, const bool contentChanged) {
    if (userCallback) {
        userCallback();
    }
    if (!contentChanged) {
        return;
    }
    ClipboardWatcher::Callback observer;
    {
        std::lock_guard<std::mutex> lock(callbackMutex_);
        observer = clipboardChangedObserver_;
    }
    if (observer) {
        observer();
    }
}

void RuntimeServices::QueueClipboardChangedCallbacks(
    const HWND messageWindow, ClipboardWatcher::Callback userCallback,
    const bool contentChanged, const std::size_t notifications) {
    if (stopping_ || (!userCallback && !contentChanged)) {
        return;
    }
    if (messageWindow == nullptr) {
        DispatchClipboardChangedCallbacks(userCallback, contentChanged);
        return;
    }
    std::lock_guard<std::mutex> lock(callbackMutex_);
    if (userCallback) {
        pendingUserCallback_ = std::move(userCallback);
        pendingUserNotifications_ += notifications;
    }
    pendingContentChanged_ = pendingContentChanged_ || contentChanged;
    if (!completionPosted_) {
        completionPosted_ = ::IsWindow(messageWindow) == FALSE ||
            ::PostMessageW(messageWindow, ClipboardCaptureCompletedMessageId(), 0, 0) != FALSE;
    }
    // Do not run a UI observer on a worker if PostMessage fails. The pending
    // state is retained for a later notification, or discarded during shutdown.
}

bool RuntimeServices::HandleClipboardCaptureCompletedMessage(const HWND window, const UINT message) {
    if (message != ClipboardCaptureCompletedMessageId()) {
        return false;
    }
    if (clipboardWatcher_.UsesMessageWindow()) {
        const auto messageWindow = clipboardWatcher_.MessageWindow();
        if (messageWindow != nullptr && window != messageWindow) {
            return false;
        }
    }
    ClipboardWatcher::Callback userCallback;
    std::size_t notifications = 0;
    bool contentChanged = false;
    {
        std::lock_guard<std::mutex> lock(callbackMutex_);
        userCallback = std::move(pendingUserCallback_);
        notifications = std::exchange(pendingUserNotifications_, 0);
        contentChanged = std::exchange(pendingContentChanged_, false);
        completionPosted_ = false;
    }
    for (std::size_t index = 0; index < notifications && userCallback; ++index) {
        userCallback();
    }
    DispatchClipboardChangedCallbacks({}, contentChanged);
    return true;
}

void RuntimeServices::RequestThumbnailBackfill() {
    if (stopping_ || !thumbnailDatabase_) {
        return;
    }
    backfillRequested_ = true;
    if (backfillQueued_.exchange(true)) {
        return;
    }
    if (!thumbnailBackfillWorker_.TryPost([this] {
            const auto previousPriority = ::GetThreadPriority(::GetCurrentThread());
            ::SetThreadPriority(::GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
            do {
                backfillRequested_ = false;
                try {
                    BackfillThumbnails();
                } catch (...) {
                    ::OutputDebugStringW(L"WinClipboardX: thumbnail backfill failed.\n");
                }
            } while (!stopping_ && backfillRequested_.exchange(false));
            backfillQueued_ = false;
            // A request arriving between the loop test and flag clear must
            // still receive a pass.
            if (!stopping_ && backfillRequested_.exchange(false)) {
                RequestThumbnailBackfill();
            }
            ::SetThreadPriority(::GetCurrentThread(), previousPriority);
        })) {
        backfillQueued_ = false;
    }
}

void RuntimeServices::WaitForThumbnailBackfill() {
    thumbnailBackfillWorker_.WaitForIdle();
}

void RuntimeServices::RunDataMaintenance(const std::function<void()>& operation) {
    std::lock_guard<std::mutex> lock(dataMaintenanceMutex_);
    operation();
}

void RuntimeServices::UpdateCaptureSettings(const bool ignoreDuplicates, const unsigned int historyLimit) {
    {
        std::lock_guard<std::mutex> lock(captureMutex_);
        requestedIgnoreDuplicates_ = ignoreDuplicates;
        requestedHistoryLimit_ = historyLimit;
    }
    // Applying a lower retention limit can delete rows. Keep that work off the
    // UI thread and serialize it with captures and asset cleanup.
    storageWorker_.TryPost([this] {
        bool changed = false;
        RunDataMaintenance([&] { changed = ApplyCaptureSettings(); });
        if (changed && messageWindow_ != nullptr) {
            QueueClipboardChangedCallbacks(messageWindow_, {}, true);
        }
    });
}

bool RuntimeServices::ApplyCaptureSettings() {
    bool ignoreDuplicates;
    unsigned int historyLimit;
    {
        std::lock_guard<std::mutex> lock(captureMutex_);
        ignoreDuplicates = requestedIgnoreDuplicates_;
        historyLimit = requestedHistoryLimit_;
    }
    return clipboardCaptureService_ && clipboardCaptureService_->UpdateCaptureSettings(ignoreDuplicates, historyLimit);
}

void RuntimeServices::BackfillThumbnails() {
    struct ImageRow {
        long long rowId;
        std::wstring original;
        std::wstring thumbnail;
    };
    auto resolvePath = [this](const std::wstring& path) {
        const std::filesystem::path stored(path);
        return stored.is_absolute() ? stored : std::filesystem::path(imageStoreRoot_) / stored;
    };
    auto samePath = [](const std::filesystem::path& left, const std::filesystem::path& right) {
        return ::_wcsicmp(left.lexically_normal().c_str(), right.lexically_normal().c_str()) == 0;
    };
    for (const auto* table : {L"history_items", L"favorites"}) {
        // Repair recent captures first; their images are most likely visible.
        long long afterRowId = std::numeric_limits<long long>::max();
        for (;;) {
            if (stopping_) {
                return;
            }
            std::vector<ImageRow> rows;
            {
                auto statement = thumbnailDatabase_->Prepare(
                    std::wstring(L"SELECT rowid, COALESCE(image_rel_path, ''), COALESCE(thumb_rel_path, '') FROM ") + table +
                    L" WHERE item_kind = 'image' AND rowid <= ? ORDER BY rowid DESC LIMIT 64");
                statement.Bind(1, afterRowId);
                while (statement.Step()) {
                    rows.push_back({statement.ColumnInt64(0), statement.ColumnText(1), statement.ColumnText(2)});
                }
            }
            if (rows.empty()) {
                break;
            }
            bool changed = false;
            for (const auto& row : rows) {
                if (stopping_) {
                    return;
                }
                afterRowId = row.rowId;
                if (row.original.empty()) {
                    continue;
                }
                try {
                    std::unique_lock<std::mutex> lock(dataMaintenanceMutex_);
                    auto rowStillCurrent = [&] {
                        auto current = thumbnailDatabase_->Prepare(std::wstring(L"SELECT 1 FROM ") + table +
                            L" WHERE rowid = ? AND item_kind='image' AND image_rel_path = ? AND COALESCE(thumb_rel_path, '') = ?");
                        current.Bind(1, row.rowId);
                        current.Bind(2, row.original);
                        current.Bind(3, row.thumbnail);
                        return current.Step();
                    };
                    if (stopping_ || !rowStillCurrent()) continue;
                    const auto source = resolvePath(row.original).lexically_normal();
                    const auto oldThumbnail = row.thumbnail.empty() ? std::filesystem::path{} :
                        resolvePath(row.thumbnail).lexically_normal();
                    const auto targetPath = row.thumbnail.empty() || samePath(oldThumbnail, source)
                        ? ThumbnailWorker::CachePathForImage(row.original) : row.thumbnail;
                    const auto target = resolvePath(targetPath);
                    if (samePath(target, source)) {
                        continue;
                    }
                    if (!FileHasBytes(target)) {
                        lock.unlock();
                        const auto bytes = thumbnailGenerateHandler_({source.wstring(), target.wstring(), {}, thumbnailMaxWidth_, thumbnailMaxHeight_});
                        lock.lock();
                        if (stopping_ || !rowStillCurrent() || !FileHasBytes(source)) continue;
                        if (!FileHasBytes(target)) {
                            if (!bytes || bytes->empty() || !WriteBinaryFile(target, *bytes)) continue;
                            changed = true;
                        }
                    }
                    if (targetPath != row.thumbnail) {
                        auto update = thumbnailDatabase_->Prepare(std::wstring(L"UPDATE ") + table +
                            L" SET thumb_rel_path = ? WHERE rowid = ? AND image_rel_path = ? AND COALESCE(thumb_rel_path, '') = ?");
                        update.Bind(1, targetPath);
                        update.Bind(2, row.rowId);
                        update.Bind(3, row.original);
                        update.Bind(4, row.thumbnail);
                        update.Execute();
                        changed = true;
                    }
                } catch (...) {
                    ::OutputDebugStringW(L"WinClipboardX: unable to repair an image thumbnail.\n");
                }
            }
            if (changed && !stopping_ && messageWindow_ != nullptr) {
                QueueClipboardChangedCallbacks(messageWindow_, {}, true);
            }
            if (afterRowId == std::numeric_limits<long long>::min()) {
                break;
            }
            --afterRowId;
        }
    }
}

}  // namespace winclipboardx
