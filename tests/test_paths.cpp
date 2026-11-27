#include <doctest/doctest.h>

#include <cstdlib>
#include <filesystem>

#include "app/AppPaths.h"
#include "TestProfile.h"

TEST_CASE("AppPaths uses WinClipboardX under LOCALAPPDATA by default") {
    const auto path = winclipboardx::AppPaths::DefaultDataDirectoryForTest(L"C:\\Users\\Tester\\AppData\\Local");
    CHECK(path == L"C:\\Users\\Tester\\AppData\\Local\\WinClipboardX");
}

TEST_CASE("AppPaths builds canonical file locations") {
    const auto base = std::wstring(L"C:\\Data\\WinClipboardX");
    CHECK(winclipboardx::AppPaths::DatabasePathForTest(base) == L"C:\\Data\\WinClipboardX\\WinClipboardX.db");
    CHECK(winclipboardx::AppPaths::SettingsPathForTest(base) == L"C:\\Data\\WinClipboardX\\settings.json");
}

TEST_CASE("fixture default paths and standard temporary paths use the process profile") {
    namespace fs = std::filesystem;
    using winclipboardx::AppPaths;
    const auto* local = ::_wgetenv(L"LOCALAPPDATA");
    REQUIRE(local != nullptr);
    const fs::path base(local);
    REQUIRE(base.filename() == L"Local");
    // The executable may use a SUBST drive while the fixture uses its final DOS path.
    const auto profile = winclipboardx::test::TestProfile::buildFixtureParent() / base.parent_path().filename();
    CHECK(fs::is_directory(profile / L"Local"));
    CHECK(AppPaths::BootstrapPath() == AppPaths::BootstrapPathForTest(base.wstring()));
    const auto data = AppPaths::DefaultDataDirectoryForTest(base.wstring());
    CHECK(AppPaths::DefaultDataDirectory() == data);
    CHECK(AppPaths::DatabasePath() == AppPaths::DatabasePathForTest(data));
    CHECK(AppPaths::SettingsPath() == AppPaths::SettingsPathForTest(data));
    CHECK(fs::equivalent(fs::temp_directory_path(), base.parent_path() / L"Temp"));
}

TEST_CASE("fixture setup refuses a temporary parent that overlaps its protected directory") {
    const auto temp = std::filesystem::temp_directory_path();
    CHECK_THROWS_AS(winclipboardx::test::TestProfile{temp}, std::runtime_error);
    CHECK_THROWS_AS(winclipboardx::test::TestProfile{temp.parent_path()}, std::runtime_error);
    CHECK(std::filesystem::equivalent(std::filesystem::current_path(), temp));
}
