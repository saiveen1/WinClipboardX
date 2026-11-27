#pragma once

#include <string>
#include <functional>
#include <mutex>
#include <cstdint>
#include <vector>

#include <windows.h>

namespace winclipboardx {

class ClipboardWatcher {
public:
    using Callback = std::function<void()>;
    struct MessageWindowHooks {
        std::function<bool(HWND messageWindow)> registerListener;
        std::function<void(HWND messageWindow)> unregisterListener;
    };
    using TickCountProvider = std::function<std::uint64_t()>;

    void Start(Callback onChanged);
    bool StartMessageWindow(HWND messageWindow, Callback onChanged, UINT updateMessage = WM_CLIPBOARDUPDATE);
    void Stop();
    void SuppressForInternalPaste();
    void SuppressForInternalPasteBurst(unsigned int minimumNotifications, std::uint64_t durationMs);
    void TrackInternalTextDedup(std::wstring dedupKey, std::uint64_t durationMs);
    void TrackInternalImageDedup(std::wstring dedupKey, std::uint64_t durationMs);
    void NotifyClipboardChanged();
    bool RouteWindowMessage(HWND window, UINT message, WPARAM wParam = 0, LPARAM lParam = 0);
    void SetMessageWindowHooks(MessageWindowHooks hooks);
    void SetTickCountProvider(TickCountProvider provider);
    void SetSequenceNumberProvider(std::function<DWORD()> provider);
    void TrackInternalClipboardSequence(DWORD sequence);
    bool IsInternalClipboardSequence(DWORD sequence) const;
    bool ConsumeIgnoredTextCapture(const std::wstring& dedupKey);
    bool ConsumeIgnoredImageCapture(const std::wstring& dedupKey);

    bool IsRunning() const;
    bool UsesMessageWindow() const;
    HWND MessageWindow() const;
    UINT ClipboardUpdateMessage() const;
    unsigned int PendingSuppressedNotifications() const;

private:
    struct IgnoredCaptureEntry {
        std::wstring dedupKey;
        std::uint64_t expiresAt = 0;
    };

    void UnregisterMessageWindowListenerLocked();
    bool PrepareDispatchLocked(Callback& callback);
    void TrackIgnoredCaptureLocked(std::vector<IgnoredCaptureEntry>& entries, std::wstring dedupKey, std::uint64_t durationMs);
    bool ConsumeIgnoredCaptureLocked(std::vector<IgnoredCaptureEntry>& entries, const std::wstring& dedupKey);
    void PruneExpiredCapturesLocked(std::vector<IgnoredCaptureEntry>& entries, std::uint64_t now);

    mutable std::mutex mutex_;
    Callback onChanged_;
    MessageWindowHooks messageWindowHooks_;
    TickCountProvider tickCountProvider_;
    std::function<DWORD()> sequenceNumberProvider_;
    DWORD internalClipboardSequence_ = 0;
    unsigned int suppressedNotifications_ = 0;
    std::uint64_t suppressUntilTick_ = 0;
    std::vector<IgnoredCaptureEntry> ignoredTextCaptures_;
    std::vector<IgnoredCaptureEntry> ignoredImageCaptures_;
    bool running_ = false;
    bool usesMessageWindow_ = false;
    bool messageWindowRegistered_ = false;
    HWND messageWindow_ = nullptr;
    UINT clipboardUpdateMessage_ = WM_CLIPBOARDUPDATE;
};

}  // namespace winclipboardx
