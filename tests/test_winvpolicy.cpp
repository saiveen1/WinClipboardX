#include <doctest/doctest.h>

#include "platform/WinVPolicy.h"

TEST_CASE("WinVPolicy detects Win+V disable marker from uppercase DisabledHotkeys entries") {
    CHECK_FALSE(winclipboardx::WinVPolicy::DisabledHotkeysDisablesWinVForTest(L""));
    CHECK_FALSE(winclipboardx::WinVPolicy::DisabledHotkeysDisablesWinVForTest(L"abcv"));
    CHECK(winclipboardx::WinVPolicy::DisabledHotkeysDisablesWinVForTest(L"ABV"));
}

TEST_CASE("WinVPolicy disable transform ensures uppercase V is present exactly as a marker") {
    CHECK(winclipboardx::WinVPolicy::DisabledHotkeysAfterDisableForTest(L"") == L"V");
    CHECK(winclipboardx::WinVPolicy::DisabledHotkeysAfterDisableForTest(L"AB") == L"ABV");
    CHECK(winclipboardx::WinVPolicy::DisabledHotkeysAfterDisableForTest(L"v") == L"vV");
    CHECK(winclipboardx::WinVPolicy::DisabledHotkeysAfterDisableForTest(L"AVZ") == L"AVZ");
}

TEST_CASE("WinVPolicy restore transform removes uppercase V and leaves unrelated hotkeys intact") {
    CHECK(winclipboardx::WinVPolicy::DisabledHotkeysAfterRestoreForTest(L"V") == L"");
    CHECK(winclipboardx::WinVPolicy::DisabledHotkeysAfterRestoreForTest(L"ABCV") == L"ABC");
    CHECK(winclipboardx::WinVPolicy::DisabledHotkeysAfterRestoreForTest(L"vVZV") == L"vZ");
}
