#include "platform/WinVPolicy.h"

#include <algorithm>
#include <string>

#include <windows.h>

namespace winclipboardx {
namespace {

constexpr wchar_t kExplorerAdvancedPath[] = L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Advanced";
constexpr wchar_t kDisabledHotkeysValue[] = L"DisabledHotkeys";
constexpr wchar_t kWinVMarker = L'V';

struct DisabledHotkeysState {
    bool exists = false;
    std::wstring value;
};

bool DisabledHotkeysDisablesWinV(std::wstring_view disabledHotkeys) {
    return disabledHotkeys.find(kWinVMarker) != std::wstring_view::npos;
}

std::wstring DisabledHotkeysAfterDisable(std::wstring_view disabledHotkeys) {
    std::wstring updated(disabledHotkeys);
    if (!DisabledHotkeysDisablesWinV(disabledHotkeys)) {
        updated.push_back(kWinVMarker);
    }
    return updated;
}

std::wstring DisabledHotkeysAfterRestore(std::wstring_view disabledHotkeys) {
    std::wstring updated(disabledHotkeys);
    updated.erase(std::remove(updated.begin(), updated.end(), kWinVMarker), updated.end());
    return updated;
}

bool ReadDisabledHotkeysState(DisabledHotkeysState& state) {
    state = {};

    HKEY key = nullptr;
    const auto openStatus = RegOpenKeyExW(HKEY_CURRENT_USER, kExplorerAdvancedPath, 0, KEY_READ, &key);
    if (openStatus == ERROR_FILE_NOT_FOUND) {
        return true;
    }
    if (openStatus != ERROR_SUCCESS) {
        return false;
    }

    DWORD type = REG_NONE;
    DWORD size = 0;
    auto queryStatus = RegQueryValueExW(key, kDisabledHotkeysValue, nullptr, &type, nullptr, &size);
    if (queryStatus == ERROR_FILE_NOT_FOUND) {
        RegCloseKey(key);
        return true;
    }
    if (queryStatus != ERROR_SUCCESS || (type != REG_SZ && type != REG_EXPAND_SZ)) {
        RegCloseKey(key);
        return false;
    }

    state.exists = true;
    if (size == 0) {
        RegCloseKey(key);
        return true;
    }

    std::wstring buffer(size / sizeof(wchar_t), L'\0');
    queryStatus = RegQueryValueExW(key, kDisabledHotkeysValue, nullptr, nullptr,
                                   reinterpret_cast<LPBYTE>(buffer.data()), &size);
    RegCloseKey(key);

    if (queryStatus != ERROR_SUCCESS) {
        return false;
    }

    while (!buffer.empty() && buffer.back() == L'\0') {
        buffer.pop_back();
    }

    state.value = std::move(buffer);
    return true;
}

bool WriteDisabledHotkeysValue(std::wstring_view disabledHotkeys) {
    HKEY key = nullptr;
    const auto createStatus = RegCreateKeyExW(HKEY_CURRENT_USER, kExplorerAdvancedPath, 0, nullptr, 0,
                                              KEY_SET_VALUE, nullptr, &key, nullptr);
    if (createStatus != ERROR_SUCCESS) {
        return false;
    }

    const std::wstring value(disabledHotkeys);
    const auto dataSize = static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t));
    const auto setStatus = RegSetValueExW(key, kDisabledHotkeysValue, 0, REG_SZ,
                                          reinterpret_cast<const BYTE*>(value.c_str()), dataSize);
    RegCloseKey(key);
    return setStatus == ERROR_SUCCESS;
}

bool DeleteDisabledHotkeysValue() {
    HKEY key = nullptr;
    const auto openStatus = RegOpenKeyExW(HKEY_CURRENT_USER, kExplorerAdvancedPath, 0, KEY_SET_VALUE, &key);
    if (openStatus == ERROR_FILE_NOT_FOUND) {
        return true;
    }
    if (openStatus != ERROR_SUCCESS) {
        return false;
    }

    const auto deleteStatus = RegDeleteValueW(key, kDisabledHotkeysValue);
    RegCloseKey(key);
    return deleteStatus == ERROR_SUCCESS || deleteStatus == ERROR_FILE_NOT_FOUND;
}

bool RestartExplorer() {
    DWORD explorerPid = 0;
    if (const auto shellWindow = FindWindowW(L"Shell_TrayWnd", nullptr); shellWindow != nullptr) {
        GetWindowThreadProcessId(shellWindow, &explorerPid);
    }

    if (explorerPid != 0) {
        HANDLE process = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, explorerPid);
        if (process == nullptr) {
            return false;
        }

        const BOOL terminated = TerminateProcess(process, 0);
        if (terminated != FALSE) {
            WaitForSingleObject(process, 5000);
            Sleep(250);
        }
        CloseHandle(process);

        if (terminated == FALSE) {
            return false;
        }
    }

    STARTUPINFOW startupInfo{};
    startupInfo.cb = sizeof(startupInfo);
    PROCESS_INFORMATION processInfo{};
    std::wstring commandLine = L"explorer.exe";

    const BOOL launched = CreateProcessW(nullptr, commandLine.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr,
                                         &startupInfo, &processInfo);
    if (launched == FALSE) {
        return false;
    }

    CloseHandle(processInfo.hThread);
    CloseHandle(processInfo.hProcess);
    return true;
}

bool ApplyDisablePolicy() {
    DisabledHotkeysState state;
    if (!ReadDisabledHotkeysState(state)) {
        return false;
    }

    const auto updated = DisabledHotkeysAfterDisable(state.value);
    if (state.exists && updated == state.value) {
        return true;
    }

    return WriteDisabledHotkeysValue(updated) && RestartExplorer();
}

bool ApplyRestorePolicy() {
    DisabledHotkeysState state;
    if (!ReadDisabledHotkeysState(state)) {
        return false;
    }

    const auto updated = DisabledHotkeysAfterRestore(state.value);
    const bool shouldDelete = updated.empty();
    const bool changed = shouldDelete ? state.exists : (!state.exists || updated != state.value);
    if (!changed) {
        return true;
    }

    return (shouldDelete ? DeleteDisabledHotkeysValue() : WriteDisabledHotkeysValue(updated)) && RestartExplorer();
}

}  // namespace

bool WinVPolicy::IsSystemWinVDisabled() {
    DisabledHotkeysState state;
    return ReadDisabledHotkeysState(state) && DisabledHotkeysDisablesWinV(state.value);
}

bool WinVPolicy::DisableSystemWinVAndRestartExplorer() {
    return ApplyDisablePolicy();
}

bool WinVPolicy::RestoreSystemWinVAndRestartExplorer() {
    return ApplyRestorePolicy();
}

bool WinVPolicy::DisabledHotkeysDisablesWinVForTest(std::wstring_view disabledHotkeys) {
    return DisabledHotkeysDisablesWinV(disabledHotkeys);
}

std::wstring WinVPolicy::DisabledHotkeysAfterDisableForTest(std::wstring_view disabledHotkeys) {
    return DisabledHotkeysAfterDisable(disabledHotkeys);
}

std::wstring WinVPolicy::DisabledHotkeysAfterRestoreForTest(std::wstring_view disabledHotkeys) {
    return DisabledHotkeysAfterRestore(disabledHotkeys);
}

}  // namespace winclipboardx
