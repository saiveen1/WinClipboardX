#pragma once

#include <functional>
#include <string>
#include <windows.h>

namespace winclipboardx {

struct SingleInstanceHooks {
    std::function<bool()> acquire;
    std::function<void()> release;
    std::wstring legacyMutexName{};
};

class SingleInstance {
public:
    explicit SingleInstance(SingleInstanceHooks hooks = {});
    SingleInstance(const SingleInstance&) = delete;
    SingleInstance& operator=(const SingleInstance&) = delete;
    bool Acquire();
    bool IsHeld() const noexcept;
    // Release and destruction of an acquired native mutex belong to the acquiring thread.
    void Release();
    ~SingleInstance();

private:
    SingleInstanceHooks hooks_;
    HANDLE mutex_ = nullptr;
    HANDLE legacyMarker_ = nullptr;
    DWORD ownerThreadId_ = 0;
    bool held_ = false;
};

}  // namespace winclipboardx
