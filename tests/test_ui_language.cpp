#include <doctest/doctest.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <utility>
#include <vector>

#include "app/Application.h"
#include "app/Settings.h"
#include "ui/UiLanguage.h"

namespace {
using namespace winclipboardx;

struct ScopedLanguage {
    std::wstring previous = UiText(L"en", L"zh-CN");
    explicit ScopedLanguage(const std::wstring& value) { SetUiLanguage(value); }
    ~ScopedLanguage() { SetUiLanguage(previous); }
};

struct LanguageTempDirectory {
    std::filesystem::path path;
    LanguageTempDirectory() {
        static std::atomic<unsigned> counter{0};
        path = std::filesystem::temp_directory_path() /
            (L"winclipboardx-language-" + std::to_wstring(::GetCurrentProcessId()) + L"-" +
             std::to_wstring(std::chrono::steady_clock::now().time_since_epoch().count()) + L"-" +
             std::to_wstring(counter.fetch_add(1)));
        std::filesystem::create_directories(path);
    }
    ~LanguageTempDirectory() {
        std::error_code error;
        std::filesystem::remove_all(path, error);
    }
};

ApplicationHooks LanguageApplicationHooks() {
    ApplicationHooks hooks;
    hooks.acquireSingleInstance = [] { return true; };
    hooks.createMainWindow = [](HINSTANCE) { return true; };
    hooks.mainWindowHandle = [] { return reinterpret_cast<HWND>(0x9901); };
    hooks.createTrayIcon = [](HWND) { return true; };
    hooks.registerToggleHotkey = [](HWND, int, const std::wstring&) { return true; };
    hooks.showMessage = [](const std::wstring&, const std::wstring&) {};
    return hooks;
}
}  // namespace

TEST_CASE("UI language switches without changing the supplied strings and follows the system when requested") {
    ScopedLanguage language(L"en");
    const wchar_t english[] = L"History";
    const wchar_t chinese[] = L"历史记录";
    CHECK(UiText(english, chinese) == english);
    SetUiLanguage(L"zh-CN");
    CHECK(UiText(english, chinese) == chinese);
    SetUiLanguage(L"system");
    CHECK(UiText(english, chinese) ==
          (PRIMARYLANGID(::GetUserDefaultUILanguage()) == LANG_CHINESE ? chinese : english));
    SetUiLanguage(L"unsupported");
    CHECK(UiText(english, chinese) ==
          (PRIMARYLANGID(::GetUserDefaultUILanguage()) == LANG_CHINESE ? chinese : english));
}

TEST_CASE("UI language settings persist and invalid or legacy settings retain a supported language") {
    LanguageTempDirectory temp;
    const auto path = temp.path / L"settings.json";
    auto settings = Settings::Defaults();
    CHECK(settings.uiLanguage == L"system");
    for (const auto* value : {L"system", L"en", L"zh-CN"}) {
        settings.uiLanguage = value;
        REQUIRE(settings.SaveToFile(path));
        CHECK(Settings::LoadFromFile(path).uiLanguage == value);
    }
    const std::pair<const char*, const wchar_t*> samples[] = {
        {R"({"uiLanguage":"zh-CN"})", L"zh-CN"},
        {R"({"ui_language":"en","uiLanguage":"zh-CN"})", L"en"},
        {R"({"ui_language":"unsupported"})", L"system"},
        {R"({"history_limit":10})", L"system"},
    };
    for (const auto& sample : samples) {
        std::ofstream output(path, std::ios::binary | std::ios::trunc);
        output << sample.first;
        output.close();
        CHECK(Settings::LoadFromFile(path).uiLanguage == sample.second);
    }
    settings.uiLanguage = L"unsupported";
    REQUIRE(settings.SaveToFile(path));
    CHECK(Settings::LoadFromFile(path).uiLanguage == L"system");
}

TEST_CASE("applying a language choice updates this session and persisted settings") {
    ScopedLanguage language(L"en");
    LanguageTempDirectory temp;
    auto settings = Settings::Defaults();
    settings.uiLanguage = L"en";
    settings.toggleHotkey = L"Alt+V";
    auto hooks = LanguageApplicationHooks();
    hooks.settingsDialogShowHandler = [](const SettingsDialogIntent&, SettingsDialogState& state) {
        state.uiLanguage = L"zh-CN";
        return true;
    };
    Application application(nullptr, settings, hooks);
    const auto path = temp.path / L"settings.json";
    application.SetSettingsPath(path.wstring());
    REQUIRE(application.Initialize());
    CHECK(std::wstring(UiText(L"English", L"中文")) == L"English");
    REQUIRE(application.HandleTrayCommand(TrayCommand::OpenSettings));
    CHECK(std::wstring(UiText(L"English", L"中文")) == L"中文");
    CHECK(Settings::LoadFromFile(path).uiLanguage == L"zh-CN");
    application.Shutdown();
}

TEST_CASE("failed settings replacement preserves the previous file and removes its temporary file") {
    LanguageTempDirectory temp;
    const auto path = temp.path / L"settings.json";
    auto settings = Settings::Defaults();
    settings.uiLanguage = L"en";
    REQUIRE(settings.SaveToFile(path));
    const auto file = ::CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ,
                                  nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    REQUIRE(file != INVALID_HANDLE_VALUE);
    settings.uiLanguage = L"zh-CN";
    CHECK_FALSE(settings.SaveToFile(path));
    ::CloseHandle(file);
    CHECK(Settings::LoadFromFile(path).uiLanguage == L"en");
    CHECK(std::distance(std::filesystem::directory_iterator(temp.path),
                        std::filesystem::directory_iterator{}) == 1);
    REQUIRE(settings.SaveToFile(path));
    CHECK(Settings::LoadFromFile(path).uiLanguage == L"zh-CN");
}

TEST_CASE("settings save failure is visible and prevents queued destructive maintenance") {
    ScopedLanguage language(L"en");
    LanguageTempDirectory temp;
    const auto path = temp.path / L"settings.json";
    std::filesystem::create_directory(path);
    auto settings = Settings::Defaults();
    settings.uiLanguage = L"en";
    settings.toggleHotkey = L"Alt+V";
    auto hooks = LanguageApplicationHooks();
    std::vector<std::wstring> messages;
    hooks.showMessage = [&](const std::wstring& message, const std::wstring&) { messages.push_back(message); };
    hooks.settingsDialogShowHandler = [](const SettingsDialogIntent&, SettingsDialogState& state) {
        state.historyClearScope = HistoryClearScope::All;
        return true;
    };
    Application application(nullptr, settings, hooks);
    application.SetSettingsPath(path.wstring());
    int clearCalls = 0;
    application.SetDataMaintenanceHandlers({}, [&](HistoryClearScope) {
        ++clearCalls;
        return HistoryClearResult{true, 1, L"cleared"};
    }, {});
    REQUIRE(application.Initialize());
    REQUIRE(application.HandleTrayCommand(TrayCommand::OpenSettings));
    CHECK(clearCalls == 0);
    REQUIRE(messages.size() == 1);
    CHECK(messages.front().find(L"could not be saved") != std::wstring::npos);
    CHECK_FALSE(application.PendingDataRootMigration().has_value());
    application.Shutdown();
}
