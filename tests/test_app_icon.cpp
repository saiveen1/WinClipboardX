#include <doctest/doctest.h>
#include <windows.h>
#include "platform/AppIcon.h"
#include "platform/TrayIcon.h"
#include "ui/MainWindow.h"

TEST_CASE("application icon resource loads at tray and high DPI sizes") {
    const auto module = ::GetModuleHandleW(nullptr);
    REQUIRE(::FindResourceW(module, MAKEINTRESOURCEW(WINCLIPBOARDX_ICON_ID), RT_GROUP_ICON));
    for (const auto size : {16, 20, 24, 32, 40, 48, 64, 128, 256}) {
        const auto icon = static_cast<HICON>(::LoadImageW(module, MAKEINTRESOURCEW(WINCLIPBOARDX_ICON_ID),
            IMAGE_ICON, size, size, LR_SHARED));
        REQUIRE(icon != nullptr);
        ICONINFO info{};
        REQUIRE(::GetIconInfo(icon, &info));
        BITMAP bitmap{};
        const auto bytes = ::GetObjectW(info.hbmColor, sizeof(bitmap), &bitmap);
        ::DeleteObject(info.hbmMask);
        ::DeleteObject(info.hbmColor);
        REQUIRE(bytes == sizeof(bitmap));
        CHECK(bitmap.bmWidth == size);
        CHECK(bitmap.bmHeight == size);
    }
    CHECK(winclipboardx::LoadApplicationIcon(true) != ::LoadIconW(nullptr, IDI_APPLICATION));
}

TEST_CASE("native popup and tray use the embedded clipboard icon") {
    winclipboardx::MainWindow window;
    REQUIRE(window.Create(::GetModuleHandleW(nullptr)));
    CHECK(reinterpret_cast<HICON>(::GetClassLongPtrW(window.Handle(), GCLP_HICON)) ==
          winclipboardx::LoadApplicationIcon(false));
    CHECK(reinterpret_cast<HICON>(::SendMessageW(window.Handle(), WM_GETICON, ICON_SMALL, 0)) ==
          winclipboardx::LoadApplicationIcon(true));
    winclipboardx::TrayIconCallbacks callbacks;
    callbacks.shellNotifyIcon = [](const winclipboardx::TrayIconShellRequest& request) {
        CHECK(request.data.hIcon == winclipboardx::LoadApplicationIcon(true));
        return true;
    };
    winclipboardx::TrayIcon tray(callbacks);
    REQUIRE(tray.Create(window.Handle()));
    REQUIRE(tray.Restore());
    tray.Destroy();
}
