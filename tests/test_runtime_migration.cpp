#include <doctest/doctest.h>
#include <filesystem>
#include <fstream>
#include <vector>

#include "app/RuntimeBootstrap.h"
#include "app/RuntimeServices.h"
#include "storage/Database.h"

namespace {
struct MigrationFixture {
    std::filesystem::path root = std::filesystem::temp_directory_path() /
        (L"winclipboardx-migration-runtime-" + std::to_wstring(::GetCurrentProcessId()) +
         L"-" + std::to_wstring(::GetTickCount64()));
    std::filesystem::path source = root / L"source";
    std::filesystem::path target = root / L"target";
    HANDLE lockedFile = INVALID_HANDLE_VALUE;
    std::vector<std::wstring> messages;
    bool saveResult = true;
    bool saveCalled = false;
    bool relaunched = false;
    bool instanceHeld = false;
    std::vector<std::string> order;
    std::function<bool(const winclipboardx::DataRootMigrationRequest&)> migrate;

    MigrationFixture() {
        REQUIRE_FALSE(std::filesystem::exists(root));
        std::filesystem::create_directories(source);
        std::ofstream(source / L"history.db") << "synthetic database";
        std::ofstream(source / L"locked.png") << "synthetic image";
        lockedFile = ::CreateFileW((source / L"locked.png").c_str(), GENERIC_READ, FILE_SHARE_READ,
                                  nullptr, OPEN_EXISTING, 0, nullptr);
        REQUIRE(lockedFile != INVALID_HANDLE_VALUE);
    }

    ~MigrationFixture() {
        ::CloseHandle(lockedFile);
        std::error_code error;
        std::filesystem::remove_all(root, error);
    }

    winclipboardx::SingleInstanceHooks InstanceHooks() {
        return {[this] {
                    order.push_back(instanceHeld ? "deny" : "acquire");
                    if (instanceHeld) return false;
                    instanceHeld = true;
                    return true;
                },
                [this] { order.push_back("release"); instanceHeld = false; }};
    }

    int Run() {
        winclipboardx::RuntimeBootstrapHooks hooks;
        hooks.singleInstance = InstanceHooks();
        hooks.migrateDataRoot = migrate;
        hooks.dataDirectory = [this] { order.push_back("plan"); return source.wstring(); };
        hooks.loadSettings = [this](const std::wstring&) {
            order.push_back("settings");
            auto settings = winclipboardx::Settings::Defaults();
            settings.toggleHotkey = L"Alt+V";
            settings.uiLanguage = L"en";
            return settings;
        };
        hooks.prepareDatabase = [this](const std::wstring&) { order.push_back("database"); return true; };
        hooks.createRuntimeServices = [] { return std::unique_ptr<winclipboardx::RuntimeServices>{}; };
        hooks.createApplication = [this](HINSTANCE, const winclipboardx::RuntimeBootstrapPlan& plan) {
            winclipboardx::ApplicationHooks app;
            app.acquireSingleInstance = [this] { order.push_back("unexpected-app-acquire"); return false; };
            app.createMainWindow = [](HINSTANCE) { return true; };
            app.mainWindowHandle = [] { return reinterpret_cast<HWND>(0x9801); };
            app.createTrayIcon = [](HWND) { return true; };
            app.registerToggleHotkey = [](HWND, int, const std::wstring&) { return true; };
            app.requestExit = [this] { order.push_back("exit"); };
            app.onShutdown = [this](winclipboardx::Application&) { order.push_back("shutdown"); };
            app.settingsDialogShowHandler = [this](const winclipboardx::SettingsDialogIntent&,
                                                  winclipboardx::SettingsDialogState& state) {
                state.dataRootPath = target.wstring();
                return true;
            };
            return std::make_unique<winclipboardx::Application>(nullptr, plan.settings, app);
        };
        hooks.runApplication = [](winclipboardx::Application& app) {
            return app.HandleTrayCommand(winclipboardx::TrayCommand::OpenSettings);
        };
        hooks.saveActiveDataRoot = [this](const std::wstring& path) {
            order.push_back("activate");
            saveCalled = true;
            CHECK(std::filesystem::path(path) == target);
            CHECK(std::filesystem::exists(source / L"history.db"));
            CHECK(std::filesystem::exists(source / L"locked.png"));
            CHECK(std::filesystem::exists(target / L"history.db"));
            CHECK(std::filesystem::exists(target / L"locked.png"));
            return saveResult;
        };
        hooks.showMessage = [this](const std::wstring& message, const std::wstring&) {
            order.push_back("message");
            messages.push_back(message);
        };
        hooks.relaunchApplication = [this](const std::wstring&) {
            order.push_back("relaunch");
            relaunched = true;
            return !instanceHeld;
        };
        return winclipboardx::RuntimeBootstrap(hooks).Run(nullptr);
    }
};
}

TEST_CASE("migration activation failure preserves both complete data directories") {
    MigrationFixture fixture;
    fixture.saveResult = false;
    CHECK(fixture.Run() == 1);
    CHECK(fixture.saveCalled);
    CHECK_FALSE(fixture.relaunched);
    CHECK(std::filesystem::exists(fixture.source / L"history.db"));
    CHECK(std::filesystem::exists(fixture.target / L"history.db"));
    REQUIRE_FALSE(fixture.messages.empty());
    CHECK(fixture.messages.back().find(fixture.target.wstring()) != std::wstring::npos);
    CHECK(fixture.order == std::vector<std::string>{"acquire", "plan", "settings", "database", "exit",
                                                   "shutdown", "activate", "message", "release"});
}

TEST_CASE("migration activates the complete target before attempting old source cleanup") {
    MigrationFixture fixture;
    CHECK(fixture.Run() == 0);
    CHECK(fixture.saveCalled);
    CHECK(fixture.relaunched);
    CHECK(std::filesystem::exists(fixture.target / L"history.db"));
    CHECK(std::filesystem::exists(fixture.target / L"locked.png"));
    REQUIRE_FALSE(fixture.messages.empty());
    CHECK(fixture.messages.back().find(L"could not be removed") != std::wstring::npos);
    CHECK(fixture.order == std::vector<std::string>{"acquire", "plan", "settings", "database", "exit",
                                                   "shutdown", "activate", "message", "release", "relaunch"});
}

TEST_CASE("px1593 competing startup is denied before plan or database access during migration") {
    MigrationFixture fixture;
    fixture.migrate = [&](const winclipboardx::DataRootMigrationRequest&) {
        fixture.order.push_back("migrate");
        winclipboardx::RuntimeBootstrapHooks contender;
        contender.singleInstance = fixture.InstanceHooks();
        contender.dataDirectory = [&] { fixture.order.push_back("unexpected-plan"); return fixture.source.wstring(); };
        contender.openDatabase = [&](const std::wstring&) {
            fixture.order.push_back("unexpected-open");
            return std::unique_ptr<winclipboardx::Database>{};
        };
        CHECK(winclipboardx::RuntimeBootstrap(contender).Run(nullptr) == 1);
        return false;
    };
    CHECK(fixture.Run() == 1);
    CHECK(fixture.order == std::vector<std::string>{"acquire", "plan", "settings", "database", "exit",
                                                   "shutdown", "migrate", "deny", "message", "release"});
}
