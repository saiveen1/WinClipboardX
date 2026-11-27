#pragma once

#include <string>

namespace winclipboardx {

// Supported persisted values: system, en and zh-CN.
std::wstring NormalizeUiLanguage(const std::wstring& value);
void SetUiLanguage(const std::wstring& value) noexcept;
const wchar_t* UiText(const wchar_t* english, const wchar_t* chinese) noexcept;

}  // namespace winclipboardx
