#include "platform/ClipboardWatcher.h"

#include <algorithm>
#include <utility>

namespace winclipboardx {
namespace {

std::uint64_t DefaultTickCount() {
    return ::GetTickCount64();
}

bool DefaultRegisterClipboardListener(HWND messageWindow) {
    if (messageWindow == nullptr) {
        return false;
    }

    if (::IsWindow(messageWindow) == FALSE) {
        return true;
    }

    return ::AddClipboardFormatListener(messageWindow) != FALSE;
}

void DefaultUnregisterClipboardListener(HWND messageWindow) {
    if (messageWindow == nullptr) {
        return;
    }

    if (::IsWindow(messageWindow) == FALSE) {
        return;
    }

    (void)::RemoveClipboardFormatListener(messageWindow);
}

}  // namespace

void ClipboardWatcher::Start(Callback onChanged) {
    std::lock_guard<std::mutex> lock(mutex_);
    UnregisterMessageWindowListenerLocked();
    onChanged_ = std::move(onChanged);
    internalClipboardSequence_ = 0;
    suppressedNotifications_ = 0;
    suppressUntilTick_ = 0;
    ignoredTextCaptures_.clear();
    ignoredImageCaptures_.clear();
    running_ = true;
    usesMessageWindow_ = false;
    messageWindow_ = nullptr;
    clipboardUpdateMessage_ = WM_CLIPBOARDUPDATE;
}

bool ClipboardWatcher::StartMessageWindow(HWND messageWindow, Callback onChanged, UINT updateMessage) {
    std::lock_guard<std::mutex> lock(mutex_);
    UnregisterMessageWindowListenerLocked();
    internalClipboardSequence_ = 0;

    if (messageWindow == nullptr) {
        onChanged_ = nullptr;
        suppressedNotifications_ = 0;
        suppressUntilTick_ = 0;
        ignoredTextCaptures_.clear();
        ignoredImageCaptures_.clear();
        running_ = false;
        usesMessageWindow_ = false;
        messageWindow_ = nullptr;
        clipboardUpdateMessage_ = WM_CLIPBOARDUPDATE;
        return false;
    }

    onChanged_ = std::move(onChanged);
    suppressedNotifications_ = 0;
    suppressUntilTick_ = 0;
    ignoredTextCaptures_.clear();
    ignoredImageCaptures_.clear();
    running_ = true;
    usesMessageWindow_ = true;
    messageWindow_ = messageWindow;
    clipboardUpdateMessage_ = updateMessage == 0 ? WM_CLIPBOARDUPDATE : updateMessage;

    const auto& registerListener =
        messageWindowHooks_.registerListener ? messageWindowHooks_.registerListener : DefaultRegisterClipboardListener;
    if (!registerListener(messageWindow_)) {
        onChanged_ = nullptr;
        running_ = false;
        usesMessageWindow_ = false;
        messageWindow_ = nullptr;
        clipboardUpdateMessage_ = WM_CLIPBOARDUPDATE;
        return false;
    }

    messageWindowRegistered_ = true;
    return true;
}

void ClipboardWatcher::Stop() {
    std::lock_guard<std::mutex> lock(mutex_);
    UnregisterMessageWindowListenerLocked();
    onChanged_ = nullptr;
    internalClipboardSequence_ = 0;
    suppressedNotifications_ = 0;
    suppressUntilTick_ = 0;
    ignoredTextCaptures_.clear();
    ignoredImageCaptures_.clear();
    running_ = false;
    usesMessageWindow_ = false;
    messageWindow_ = nullptr;
    clipboardUpdateMessage_ = WM_CLIPBOARDUPDATE;
}

void ClipboardWatcher::SuppressForInternalPaste() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!running_) {
        return;
    }

    ++suppressedNotifications_;
}

void ClipboardWatcher::SuppressForInternalPasteBurst(const unsigned int minimumNotifications, const std::uint64_t durationMs) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!running_) {
        return;
    }

    suppressedNotifications_ += minimumNotifications;
    const auto now = tickCountProvider_ ? tickCountProvider_() : DefaultTickCount();
    const auto deadline = now + durationMs;
    if (deadline > suppressUntilTick_) {
        suppressUntilTick_ = deadline;
    }
}

void ClipboardWatcher::TrackInternalTextDedup(std::wstring dedupKey, const std::uint64_t durationMs) {
    std::lock_guard<std::mutex> lock(mutex_);
    TrackIgnoredCaptureLocked(ignoredTextCaptures_, std::move(dedupKey), durationMs);
}

void ClipboardWatcher::TrackInternalImageDedup(std::wstring dedupKey, const std::uint64_t durationMs) {
    std::lock_guard<std::mutex> lock(mutex_);
    TrackIgnoredCaptureLocked(ignoredImageCaptures_, std::move(dedupKey), durationMs);
}

bool ClipboardWatcher::PrepareDispatchLocked(Callback& callback) {
    if (!running_ || !onChanged_) {
        return false;
    }

    if (internalClipboardSequence_ != 0) {
        const auto sequence = sequenceNumberProvider_ ? sequenceNumberProvider_() : ::GetClipboardSequenceNumber();
        if (sequence == internalClipboardSequence_) return false;
        internalClipboardSequence_ = 0;
    }

    const auto now = tickCountProvider_ ? tickCountProvider_() : DefaultTickCount();
    if (suppressUntilTick_ != 0) {
        if (now < suppressUntilTick_) {
            if (suppressedNotifications_ > 0) {
                --suppressedNotifications_;
            }
            return false;
        }

        // Burst suppression is time-bounded. Once that window expires, do not
        // keep consuming later real clipboard changes with stale counters.
        suppressUntilTick_ = 0;
        suppressedNotifications_ = 0;
    }

    if (suppressedNotifications_ > 0) {
        --suppressedNotifications_;
        return false;
    }

    callback = onChanged_;
    return true;
}

void ClipboardWatcher::NotifyClipboardChanged() {
    Callback callback;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!PrepareDispatchLocked(callback)) {
            return;
        }
    }

    callback();
}

bool ClipboardWatcher::RouteWindowMessage(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    (void)wParam;
    (void)lParam;

    Callback callback;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!running_ || !usesMessageWindow_) {
            return false;
        }

        if (message != clipboardUpdateMessage_) {
            return false;
        }

        if (messageWindow_ != nullptr && window != messageWindow_) {
            return false;
        }

        if (!PrepareDispatchLocked(callback)) {
            return true;
        }
    }

    callback();
    return true;
}

bool ClipboardWatcher::IsRunning() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return running_;
}

bool ClipboardWatcher::UsesMessageWindow() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return usesMessageWindow_;
}

HWND ClipboardWatcher::MessageWindow() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return messageWindow_;
}

UINT ClipboardWatcher::ClipboardUpdateMessage() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return clipboardUpdateMessage_;
}

unsigned int ClipboardWatcher::PendingSuppressedNotifications() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return suppressedNotifications_;
}

void ClipboardWatcher::SetMessageWindowHooks(MessageWindowHooks hooks) {
    std::lock_guard<std::mutex> lock(mutex_);
    messageWindowHooks_ = std::move(hooks);
}

void ClipboardWatcher::SetTickCountProvider(TickCountProvider provider) {
    std::lock_guard<std::mutex> lock(mutex_);
    tickCountProvider_ = std::move(provider);
}

void ClipboardWatcher::SetSequenceNumberProvider(std::function<DWORD()> provider) {
    std::lock_guard<std::mutex> lock(mutex_);
    sequenceNumberProvider_ = std::move(provider);
}

void ClipboardWatcher::TrackInternalClipboardSequence(const DWORD sequence) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (running_) internalClipboardSequence_ = sequence;
}

bool ClipboardWatcher::IsInternalClipboardSequence(const DWORD sequence) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return sequence != 0 && sequence == internalClipboardSequence_;
}

bool ClipboardWatcher::ConsumeIgnoredTextCapture(const std::wstring& dedupKey) {
    std::lock_guard<std::mutex> lock(mutex_);
    return ConsumeIgnoredCaptureLocked(ignoredTextCaptures_, dedupKey);
}

bool ClipboardWatcher::ConsumeIgnoredImageCapture(const std::wstring& dedupKey) {
    std::lock_guard<std::mutex> lock(mutex_);
    return ConsumeIgnoredCaptureLocked(ignoredImageCaptures_, dedupKey);
}

void ClipboardWatcher::TrackIgnoredCaptureLocked(
    std::vector<IgnoredCaptureEntry>& entries,
    std::wstring dedupKey,
    const std::uint64_t durationMs) {
    if (dedupKey.empty()) {
        return;
    }

    const auto now = tickCountProvider_ ? tickCountProvider_() : DefaultTickCount();
    PruneExpiredCapturesLocked(entries, now);
    entries.push_back(IgnoredCaptureEntry{std::move(dedupKey), now + durationMs});
}

bool ClipboardWatcher::ConsumeIgnoredCaptureLocked(
    std::vector<IgnoredCaptureEntry>& entries,
    const std::wstring& dedupKey) {
    if (dedupKey.empty()) {
        return false;
    }

    const auto now = tickCountProvider_ ? tickCountProvider_() : DefaultTickCount();
    PruneExpiredCapturesLocked(entries, now);
    const auto match = std::find_if(
        entries.begin(),
        entries.end(),
        [&dedupKey](const IgnoredCaptureEntry& entry) { return entry.dedupKey == dedupKey; });
    if (match == entries.end()) {
        return false;
    }

    entries.erase(match);
    return true;
}

void ClipboardWatcher::PruneExpiredCapturesLocked(
    std::vector<IgnoredCaptureEntry>& entries,
    const std::uint64_t now) {
    entries.erase(
        std::remove_if(
            entries.begin(),
            entries.end(),
            [now](const IgnoredCaptureEntry& entry) { return entry.expiresAt <= now; }),
        entries.end());
}

void ClipboardWatcher::UnregisterMessageWindowListenerLocked() {
    if (!messageWindowRegistered_ || messageWindow_ == nullptr) {
        messageWindowRegistered_ = false;
        return;
    }

    const auto& unregisterListener = messageWindowHooks_.unregisterListener
        ? messageWindowHooks_.unregisterListener
        : DefaultUnregisterClipboardListener;
    unregisterListener(messageWindow_);
    messageWindowRegistered_ = false;
}

}  // namespace winclipboardx
