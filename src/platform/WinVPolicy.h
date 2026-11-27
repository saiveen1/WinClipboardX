#pragma once

#include <string>
#include <string_view>

namespace winclipboardx {

class WinVPolicy {
public:
    static bool IsSystemWinVDisabled();
    static bool DisableSystemWinVAndRestartExplorer();
    static bool RestoreSystemWinVAndRestartExplorer();

    static bool DisabledHotkeysDisablesWinVForTest(std::wstring_view disabledHotkeys);
    static std::wstring DisabledHotkeysAfterDisableForTest(std::wstring_view disabledHotkeys);
    static std::wstring DisabledHotkeysAfterRestoreForTest(std::wstring_view disabledHotkeys);
};

}  // namespace winclipboardx
