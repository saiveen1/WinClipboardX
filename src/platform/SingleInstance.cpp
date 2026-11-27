#include "platform/SingleInstance.h"

#include <utility>

namespace winclipboardx {

SingleInstance::SingleInstance(SingleInstanceHooks hooks) : hooks_(std::move(hooks)) {}

bool SingleInstance::Acquire() {
    if (held_) return IsHeld();
    if (hooks_.acquire) {
        held_ = hooks_.acquire();
        return held_;
    }

    const auto* legacyName = hooks_.legacyMutexName.empty()
        ? L"Global\\WinClipboardX.MainInstance" : hooks_.legacyMutexName.c_str();
    const auto ownershipName = std::wstring(legacyName) + L".Ownership";
    const auto mutex = CreateMutexW(nullptr, FALSE, ownershipName.c_str());
    if (mutex == nullptr) return false;
    const auto result = WaitForSingleObject(mutex, 0);
    if (result != WAIT_OBJECT_0 && result != WAIT_ABANDONED) {
        CloseHandle(mutex);
        return false;
    }

    // Older instances keep an unowned handle, so any existing legacy marker blocks startup.
    const auto marker = CreateMutexW(nullptr, FALSE, legacyName);
    if (marker == nullptr || GetLastError() == ERROR_ALREADY_EXISTS) {
        if (marker != nullptr) CloseHandle(marker);
        ReleaseMutex(mutex);
        CloseHandle(mutex);
        return false;
    }
    legacyMarker_ = marker;
    mutex_ = mutex;
    ownerThreadId_ = GetCurrentThreadId();
    held_ = true;
    return true;
}

bool SingleInstance::IsHeld() const noexcept {
    return held_ && (mutex_ == nullptr || ownerThreadId_ == GetCurrentThreadId());
}

void SingleInstance::Release() {
    if (!IsHeld()) return;
    // Do not let the next new instance acquire ownership while our marker is still open.
    if (legacyMarker_ != nullptr) {
        CloseHandle(legacyMarker_);
        legacyMarker_ = nullptr;
    }
    if (mutex_ != nullptr && !ReleaseMutex(mutex_)) return;
    held_ = false;
    if (mutex_ != nullptr) {
        CloseHandle(mutex_);
        mutex_ = nullptr;
        ownerThreadId_ = 0;
    } else if (hooks_.release) {
        hooks_.release();
    }
}

SingleInstance::~SingleInstance() {
    Release();
    if (legacyMarker_ != nullptr) CloseHandle(legacyMarker_);
    if (mutex_ != nullptr) CloseHandle(mutex_);
}

}  // namespace winclipboardx
