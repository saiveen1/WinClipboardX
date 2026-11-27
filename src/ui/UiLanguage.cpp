#include "ui/UiLanguage.h"

#include <atomic>
#include <windows.h>

namespace winclipboardx {
namespace {

bool SystemUsesChinese() noexcept {
    return PRIMARYLANGID(::GetUserDefaultUILanguage()) == LANG_CHINESE;
}

std::atomic<bool> useChinese{SystemUsesChinese()};

}  // namespace

std::wstring NormalizeUiLanguage(const std::wstring& value) {
    if (value == L"en") return L"en";
    if (value == L"zh-CN") return L"zh-CN";
    return L"system";
}

void SetUiLanguage(const std::wstring& value) noexcept {
    useChinese.store(value == L"zh-CN" || (value != L"en" && SystemUsesChinese()),
                     std::memory_order_relaxed);
}

const wchar_t* UiText(const wchar_t* english, const wchar_t* chinese) noexcept {
    return useChinese.load(std::memory_order_relaxed) ? chinese : english;
}

}  // namespace winclipboardx
