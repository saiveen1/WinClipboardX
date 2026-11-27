#include <doctest/doctest.h>

#include "app/Settings.h"

TEST_CASE("Settings default to Win+V and include the Win+V contract fields") {
    const auto settings = winclipboardx::Settings::Defaults();
    CHECK(settings.toggleHotkey == L"Win+V");
    CHECK(settings.ignoreDuplicates == true);
    CHECK(settings.historyLimit == 0U);
    CHECK(settings.compactListLayout == false);
    CHECK(settings.showListDetails == true);
    CHECK(settings.windowAnchorMode == L"bottom_right");
    CHECK(settings.systemWinVDisabledByApp == false);
    CHECK(settings.autoHideOnFocusLoss == true);
}
