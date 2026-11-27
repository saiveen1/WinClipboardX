#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

#include <doctest/doctest.h>

#include "app/Settings.h"

namespace {

class ScopedTempDir {
public:
    ScopedTempDir() {
        static std::atomic<unsigned long long> counter{0};
        const auto uniqueId = std::to_string(
            static_cast<unsigned long long>(std::chrono::steady_clock::now().time_since_epoch().count())) +
                              "-" + std::to_string(counter.fetch_add(1));
        path_ = std::filesystem::temp_directory_path() / "winclipboardx-settings-persistence" / uniqueId;
        std::filesystem::create_directories(path_);
    }

    ~ScopedTempDir() {
        std::error_code error;
        std::filesystem::remove_all(path_, error);
    }

    const std::filesystem::path& path() const noexcept {
        return path_;
    }

private:
    std::filesystem::path path_;
};

void CheckSettingsEqual(const winclipboardx::Settings& actual, const winclipboardx::Settings& expected) {
    CHECK(actual.toggleHotkey == expected.toggleHotkey);
    CHECK(actual.ignoreDuplicates == expected.ignoreDuplicates);
    CHECK(actual.historyLimit == expected.historyLimit);
    CHECK(actual.autoFocusSearch == expected.autoFocusSearch);
    CHECK(actual.hideAfterPaste == expected.hideAfterPaste);
    CHECK(actual.pasteToTop == expected.pasteToTop);
    CHECK(actual.compactListLayout == expected.compactListLayout);
    CHECK(actual.showListDetails == expected.showListDetails);
    CHECK(actual.windowWidth == expected.windowWidth);
    CHECK(actual.windowHeight == expected.windowHeight);
    CHECK(actual.windowAnchorMode == expected.windowAnchorMode);
    CHECK(actual.enableImagePreview == expected.enableImagePreview);
    CHECK(actual.systemWinVDisabledByApp == expected.systemWinVDisabledByApp);
    CHECK(actual.autoHideOnFocusLoss == expected.autoHideOnFocusLoss);
    CHECK(actual.uiLanguage == expected.uiLanguage);
}

void WriteTextFile(const std::filesystem::path& path, const std::string& content) {
    std::filesystem::create_directories(path.parent_path());
    std::ofstream output(path, std::ios::binary);
    REQUIRE(output.is_open());
    output << content;
    output.close();
}

}  // namespace

TEST_CASE("settings save and load round-trip the persisted fields") {
    ScopedTempDir tempDir;
    const auto settingsPath = tempDir.path() / "nested" / "settings.json";

    winclipboardx::Settings settings = winclipboardx::Settings::Defaults();
    settings.toggleHotkey = L"Win+V";
    settings.ignoreDuplicates = false;
    settings.historyLimit = 128U;
    settings.autoFocusSearch = true;
    settings.hideAfterPaste = false;
    settings.pasteToTop = false;
    settings.compactListLayout = true;
    settings.showListDetails = false;
    settings.windowWidth = 777;
    settings.windowHeight = 555;
    settings.windowAnchorMode = L"bottom_left";
    settings.enableImagePreview = false;
    settings.systemWinVDisabledByApp = true;
    settings.autoHideOnFocusLoss = false;
    settings.uiLanguage = L"zh-CN";

    REQUIRE(settings.SaveToFile(settingsPath) == true);
    REQUIRE(std::filesystem::exists(settingsPath));

    const auto loaded = winclipboardx::Settings::LoadFromFile(settingsPath);
    CheckSettingsEqual(loaded, settings);
}

TEST_CASE("settings load returns defaults when the file is missing") {
    ScopedTempDir tempDir;
    const auto settingsPath = tempDir.path() / "missing" / "settings.json";

    const auto loaded = winclipboardx::Settings::LoadFromFile(settingsPath);

    CheckSettingsEqual(loaded, winclipboardx::Settings::Defaults());
}

TEST_CASE("settings load returns provided base settings for malformed JSON") {
    ScopedTempDir tempDir;
    const auto settingsPath = tempDir.path() / "broken.json";

    winclipboardx::Settings base = winclipboardx::Settings::Defaults();
    base.toggleHotkey = L"Alt+V";
    base.historyLimit = 33U;
    base.windowWidth = 901;
    base.windowHeight = 444;
    base.enableImagePreview = false;
    base.autoHideOnFocusLoss = false;

    WriteTextFile(settingsPath, "{ this is not valid json ");

    const auto loaded = winclipboardx::Settings::LoadFromFile(settingsPath, base);

    CheckSettingsEqual(loaded, base);
}

TEST_CASE("settings load overlays valid JSON values from both camelCase and snake_case keys and keeps base values for missing or invalid fields") {
    ScopedTempDir tempDir;
    const auto settingsPath = tempDir.path() / "partial.json";

    winclipboardx::Settings base = winclipboardx::Settings::Defaults();
    base.toggleHotkey = L"Win+Shift+V";
    base.ignoreDuplicates = true;
    base.historyLimit = 48U;
    base.autoFocusSearch = false;
    base.hideAfterPaste = true;
    base.pasteToTop = true;
    base.compactListLayout = false;
    base.showListDetails = true;
    base.windowWidth = 500;
    base.windowHeight = 600;
    base.windowAnchorMode = L"bottom_right";
    base.enableImagePreview = true;
    base.systemWinVDisabledByApp = false;
    base.autoHideOnFocusLoss = true;

    WriteTextFile(
        settingsPath,
        R"({
            "toggleHotkey": "Ctrl+Alt+V",
            "ignore_duplicates": false,
            "history_limit": "many",
            "compact_list_layout": true,
            "show_list_details": false,
            "window_width": 888,
            "windowHeight": null,
            "window_anchor_mode": "top_left",
            "enable_image_preview": false,
            "system_win_v_disabled_by_app": true,
            "auto_hide_on_focus_loss": false
        })");

    const auto loaded = winclipboardx::Settings::LoadFromFile(settingsPath, base);

    CHECK(loaded.toggleHotkey == L"Ctrl+Alt+V");
    CHECK(loaded.ignoreDuplicates == false);
    CHECK(loaded.historyLimit == 48U);
    CHECK(loaded.autoFocusSearch == false);
    CHECK(loaded.hideAfterPaste == true);
    CHECK(loaded.pasteToTop == true);
    CHECK(loaded.compactListLayout == true);
    CHECK(loaded.showListDetails == false);
    CHECK(loaded.windowWidth == 888);
    CHECK(loaded.windowHeight == 600);
    CHECK(loaded.windowAnchorMode == L"top_left");
    CHECK(loaded.enableImagePreview == false);
    CHECK(loaded.systemWinVDisabledByApp == true);
    CHECK(loaded.autoHideOnFocusLoss == false);
}

TEST_CASE("settings save writes a normalized snake_case contract while remaining readable by the loader") {
    ScopedTempDir tempDir;
    const auto settingsPath = tempDir.path() / "snake_case.json";

    winclipboardx::Settings settings = winclipboardx::Settings::Defaults();
    settings.toggleHotkey = L"Alt+V";
    settings.compactListLayout = true;
    settings.showListDetails = false;
    settings.windowAnchorMode = L"top_right";
    settings.systemWinVDisabledByApp = true;

    REQUIRE(settings.SaveToFile(settingsPath) == true);

    const auto text = [&settingsPath]() {
        std::ifstream input(settingsPath, std::ios::binary);
        REQUIRE(input.is_open());
        return std::string(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
    }();

    CHECK(text.find("\"toggle_hotkey\"") != std::string::npos);
    CHECK(text.find("\"compact_list_layout\"") != std::string::npos);
    CHECK(text.find("\"show_list_details\"") != std::string::npos);
    CHECK(text.find("\"window_anchor_mode\"") != std::string::npos);
    CHECK(text.find("\"system_win_v_disabled_by_app\"") != std::string::npos);
    CHECK(text.find("\"ui_language\"") != std::string::npos);
    CHECK(text.find("\"toggleHotkey\"") == std::string::npos);
    CHECK(text.find("\"compactListLayout\"") == std::string::npos);
    CHECK(text.find("\"showListDetails\"") == std::string::npos);
    CHECK(text.find("\"windowAnchorMode\"") == std::string::npos);
    CHECK(text.find("\"systemWinVDisabledByApp\"") == std::string::npos);

    const auto loaded = winclipboardx::Settings::LoadFromFile(settingsPath);
    CheckSettingsEqual(loaded, settings);
}

TEST_CASE("settings ignore obsolete import keys and omit them when resaved") {
    ScopedTempDir tempDir;
    const auto path = tempDir.path() / "legacy-settings.json";
    WriteTextFile(path, R"({
        "auto_import_quickclipboard": true,
        "autoImportQuickClipboard": true,
        "last_import_source": "D:\\Legacy",
        "lastImportSource": "D:\\Legacy",
        "toggle_hotkey": "Alt+V",
        "historyLimit": 42,
        "ui_language": "zh-CN"
    })");

    auto expected = winclipboardx::Settings::Defaults();
    expected.toggleHotkey = L"Alt+V";
    expected.historyLimit = 42;
    expected.uiLanguage = L"zh-CN";
    const auto loaded = winclipboardx::Settings::LoadFromFile(path);
    CheckSettingsEqual(loaded, expected);
    REQUIRE(loaded.SaveToFile(path));

    std::ifstream input(path, std::ios::binary);
    REQUIRE(input.is_open());
    const std::string text{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
    CHECK(text.find("\"auto_import_quickclipboard\"") == std::string::npos);
    CHECK(text.find("\"autoImportQuickClipboard\"") == std::string::npos);
    CHECK(text.find("\"last_import_source\"") == std::string::npos);
    CHECK(text.find("\"lastImportSource\"") == std::string::npos);
    CheckSettingsEqual(winclipboardx::Settings::LoadFromFile(path), expected);
}
