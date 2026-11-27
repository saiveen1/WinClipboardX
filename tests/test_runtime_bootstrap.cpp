#include <memory>
#include <stdexcept>
#include <vector>

#include <Windows.h>

#include <chrono>
#include <cstring>
#include <filesystem>
#include <optional>
#include <thread>

#include <doctest/doctest.h>

#include "app/Application.h"
#include "app/ClipboardController.h"
#include "app/RuntimeBootstrap.h"
#include "app/RuntimeServices.h"
#include "storage/Database.h"
#include "storage/FavoritesRepository.h"
#include "storage/HistoryRepository.h"
#include "platform/ClipboardWatcher.h"
#include "platform/TrayIcon.h"
#include "ui/MainWindow.h"
#include "ui/PreviewWindow.h"

namespace {

class ScopedDirectory {
public:
    explicit ScopedDirectory(const std::wstring& prefix) {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path_ = std::filesystem::temp_directory_path()
            / (prefix + L"-" + std::to_wstring(::GetCurrentProcessId()) + L"-" + std::to_wstring(stamp));
        std::filesystem::create_directories(path_);
    }

    ~ScopedDirectory() {
        std::error_code error;
        std::filesystem::remove_all(path_, error);
    }

    const std::wstring& Path() const {
        cachedPath_ = path_.wstring();
        return cachedPath_;
    }

private:
    mutable std::wstring cachedPath_;
    std::filesystem::path path_;
};

winclipboardx::RuntimeBootstrapHooks HeadlessBootstrapHooks() {
    winclipboardx::RuntimeBootstrapHooks hooks;
    hooks.singleInstance.acquire = [] { return true; };
    return hooks;
}

winclipboardx::ApplicationHooks HeadlessApplicationHooks(HWND mainWindow = reinterpret_cast<HWND>(0x4001)) {
    winclipboardx::ApplicationHooks appHooks;
    appHooks.acquireSingleInstance = [] { return true; };
    appHooks.createMainWindow = [](HINSTANCE) { return true; };
    appHooks.mainWindowHandle = [mainWindow] { return mainWindow; };
    appHooks.createTrayIcon = [](HWND) { return true; };
    appHooks.registerToggleHotkey = [](HWND, int, const std::wstring&) { return true; };
    return appHooks;
}

bool ClearClipboardContents() {
    if (::OpenClipboard(nullptr) == FALSE) {
        return false;
    }

    struct ScopedClipboardCloser {
        ~ScopedClipboardCloser() {
            (void)::CloseClipboard();
        }
    } scopedCloser;

    return ::EmptyClipboard() != FALSE;
}

std::optional<std::wstring> ReadClipboardUnicodeText() {
    if (::OpenClipboard(nullptr) == FALSE) {
        return std::nullopt;
    }

    struct ScopedClipboardCloser {
        ~ScopedClipboardCloser() {
            (void)::CloseClipboard();
        }
    } scopedCloser;

    if (::IsClipboardFormatAvailable(CF_UNICODETEXT) == FALSE) {
        return std::nullopt;
    }

    const auto handle = ::GetClipboardData(CF_UNICODETEXT);
    if (handle == nullptr) {
        return std::nullopt;
    }

    const auto* text = static_cast<const wchar_t*>(::GlobalLock(handle));
    if (text == nullptr) {
        return std::nullopt;
    }

    std::wstring value(text);
    (void)::GlobalUnlock(handle);
    return value;
}

bool SetClipboardUnicodeText(const std::wstring& text) {
    if (::OpenClipboard(nullptr) == FALSE) {
        return false;
    }

    struct ScopedClipboardCloser {
        ~ScopedClipboardCloser() {
            (void)::CloseClipboard();
        }
    } scopedCloser;

    if (::EmptyClipboard() == FALSE) {
        return false;
    }

    const auto bytes = (text.size() + 1) * sizeof(wchar_t);
    const auto handle = ::GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (handle == nullptr) {
        return false;
    }

    const auto* textBytes = reinterpret_cast<const unsigned char*>(text.c_str());
    auto* destination = static_cast<unsigned char*>(::GlobalLock(handle));
    if (destination == nullptr) {
        (void)::GlobalFree(handle);
        return false;
    }

    std::memcpy(destination, textBytes, bytes);
    (void)::GlobalUnlock(handle);

    if (::SetClipboardData(CF_UNICODETEXT, handle) == nullptr) {
        (void)::GlobalFree(handle);
        return false;
    }

    return true;
}

class ScopedClipboardText {
public:
    ScopedClipboardText() : previousText_(ReadClipboardUnicodeText()) {}

    ~ScopedClipboardText() {
        if (previousText_.has_value()) {
            (void)SetClipboardUnicodeText(*previousText_);
            return;
        }

        (void)ClearClipboardContents();
    }

private:
    std::optional<std::wstring> previousText_;
};

}  // namespace

TEST_CASE("runtime bootstrap loads settings.json by default when no load hook is provided") {
    ScopedDirectory dataDirectory(L"winclipboardx-bootstrap-settings");

    auto persisted = winclipboardx::Settings::Defaults();
    persisted.toggleHotkey = L"Ctrl+Alt+V";
    persisted.historyLimit = 42U;
    REQUIRE(persisted.SaveToFile(std::filesystem::path(dataDirectory.Path()) / L"settings.json"));

    winclipboardx::RuntimeBootstrapHooks hooks;
    hooks.dataDirectory = [&dataDirectory] {
        return dataDirectory.Path();
    };

    const auto plan = winclipboardx::RuntimeBootstrap(hooks).ComposePlan();

    CHECK(plan.settingsPath == (std::filesystem::path(dataDirectory.Path()) / L"settings.json").wstring());
    CHECK(plan.settings.toggleHotkey == L"Ctrl+Alt+V");
    CHECK(plan.settings.historyLimit == 42U);
}

TEST_CASE("runtime bootstrap composes startup paths and persisted settings before app creation") {
    std::vector<std::wstring> loadedSettingsPaths;
    bool applicationCreated = false;

    winclipboardx::RuntimeBootstrapHooks hooks;
    hooks.dataDirectory = [] {
        return L"C:\\Users\\Tester\\AppData\\Local\\WinClipboardX";
    };
    hooks.loadSettings = [&loadedSettingsPaths](const std::wstring& settingsPath) {
        loadedSettingsPaths.push_back(settingsPath);

        auto settings = winclipboardx::Settings::Defaults();
        settings.toggleHotkey = L"Ctrl+Shift+V";
        settings.historyLimit = 50U;
        return settings;
    };
    hooks.createApplication = [&applicationCreated](HINSTANCE, const winclipboardx::RuntimeBootstrapPlan& plan) {
        applicationCreated = true;
        return std::make_unique<winclipboardx::Application>(nullptr, plan.settings,
                                                            HeadlessApplicationHooks(reinterpret_cast<HWND>(0x4001)));
    };

    const auto plan = winclipboardx::RuntimeBootstrap(hooks).ComposePlan();

    CHECK(plan.dataDirectory == L"C:\\Users\\Tester\\AppData\\Local\\WinClipboardX");
    CHECK(plan.settingsPath == L"C:\\Users\\Tester\\AppData\\Local\\WinClipboardX\\settings.json");
    CHECK(plan.databasePath == L"C:\\Users\\Tester\\AppData\\Local\\WinClipboardX\\WinClipboardX.db");
    CHECK(plan.settings.toggleHotkey == L"Ctrl+Shift+V");
    CHECK(plan.settings.historyLimit == 50U);
    CHECK(loadedSettingsPaths ==
          std::vector<std::wstring>{L"C:\\Users\\Tester\\AppData\\Local\\WinClipboardX\\settings.json"});
    CHECK(applicationCreated == false);
}

TEST_CASE("runtime bootstrap opens the file-backed database by default before app initialization") {
    ScopedDirectory dataDirectory(L"winclipboardx-bootstrap-db");
    bool applicationCreated = false;

    auto hooks = HeadlessBootstrapHooks();
    hooks.dataDirectory = [&dataDirectory] {
        return dataDirectory.Path();
    };
    hooks.createApplication = [&applicationCreated](HINSTANCE, const winclipboardx::RuntimeBootstrapPlan& plan) {
        applicationCreated = true;
        return std::make_unique<winclipboardx::Application>(nullptr, plan.settings,
                                                            HeadlessApplicationHooks(reinterpret_cast<HWND>(0x4002)));
    };
    hooks.initializeApplication = [](winclipboardx::Application&) {
        return true;
    };
    hooks.runApplication = [](winclipboardx::Application&) {
        return true;
    };

    const auto exitCode = winclipboardx::RuntimeBootstrap(hooks).Run(nullptr);

    CHECK(exitCode == 0);
    CHECK(applicationCreated == true);
    CHECK(std::filesystem::exists(std::filesystem::path(dataDirectory.Path()) / L"WinClipboardX.db"));
}

TEST_CASE("runtime bootstrap falls back to default settings and initializes the app after database prep") {
    std::vector<std::string> callOrder;
    winclipboardx::Settings initializedSettings;
    bool initialized = false;

    auto hooks = HeadlessBootstrapHooks();
    hooks.dataDirectory = [] {
        return (std::filesystem::temp_directory_path() / L"runtime").wstring();
    };
    hooks.prepareDatabase = [&callOrder](const std::wstring& databasePath) {
        callOrder.emplace_back(databasePath == std::filesystem::temp_directory_path() / L"runtime" / L"WinClipboardX.db" ? "db" : "db-bad");
        return true;
    };
    hooks.createApplication = [&callOrder, &initializedSettings](HINSTANCE,
                                                                 const winclipboardx::RuntimeBootstrapPlan& plan) {
        callOrder.emplace_back("create");
        initializedSettings = plan.settings;
        return std::make_unique<winclipboardx::Application>(nullptr, plan.settings,
                                                            HeadlessApplicationHooks(reinterpret_cast<HWND>(0x4003)));
    };
    hooks.initializeApplication = [&callOrder, &initialized](winclipboardx::Application& app) {
        callOrder.emplace_back("init");
        initialized = app.Initialize();
        return initialized;
    };
    hooks.runApplication = [](winclipboardx::Application&) {
        return true;
    };

    const auto exitCode = winclipboardx::RuntimeBootstrap(hooks).Run(nullptr);

    CHECK(exitCode == 0);
    CHECK(initialized == true);
    CHECK(initializedSettings.toggleHotkey == winclipboardx::Settings::Defaults().toggleHotkey);
    CHECK(callOrder == std::vector<std::string>{"db", "create", "init"});
}

TEST_CASE("runtime bootstrap starts and stops runtime services around application lifecycle") {
    std::vector<std::string> callOrder;
    const auto hwnd = reinterpret_cast<HWND>(0x4006);

    auto hooks = HeadlessBootstrapHooks();
    hooks.dataDirectory = [] {
        return (std::filesystem::temp_directory_path() / L"runtime").wstring();
    };
    hooks.openDatabase = [&callOrder](const std::wstring&) {
        callOrder.emplace_back("open-db");
        return winclipboardx::Database::OpenInMemory();
    };
    hooks.createRuntimeServices = [&callOrder]() {
        callOrder.emplace_back("create-services");
        return std::make_unique<winclipboardx::RuntimeServices>();
    };
    hooks.startRuntimeServices = [&callOrder, hwnd](winclipboardx::RuntimeServices&,
                                                    const winclipboardx::RuntimeBootstrapPlan&,
                                                    HWND ownerWindow) {
        callOrder.emplace_back(ownerWindow == hwnd ? "start-services" : "start-services-bad");
        return true;
    };
    hooks.stopRuntimeServices = [&callOrder](winclipboardx::RuntimeServices&) {
        callOrder.emplace_back("stop-services");
    };
    hooks.createApplication = [&callOrder, hwnd](HINSTANCE, const winclipboardx::RuntimeBootstrapPlan& plan) {
        callOrder.emplace_back("create-app");
        return std::make_unique<winclipboardx::Application>(nullptr, plan.settings,
                                                            HeadlessApplicationHooks(hwnd));
    };
    hooks.initializeApplication = [&callOrder](winclipboardx::Application& application) {
        callOrder.emplace_back("init-app");
        return application.Initialize();
    };
    hooks.runApplication = [&callOrder](winclipboardx::Application&) {
        callOrder.emplace_back("run-app");
        return true;
    };

    CHECK(winclipboardx::RuntimeBootstrap(hooks).Run(nullptr) == 0);
    CHECK(callOrder == std::vector<std::string>{
                           "open-db",
                           "create-services",
                           "create-app",
                           "init-app",
                           "start-services",
                           "run-app",
                           "stop-services"});
}

TEST_CASE("runtime bootstrap stops runtime services when application creation fails") {
    std::vector<std::string> callOrder;

    auto hooks = HeadlessBootstrapHooks();
    hooks.dataDirectory = [] {
        return (std::filesystem::temp_directory_path() / L"runtime").wstring();
    };
    hooks.openDatabase = [&callOrder](const std::wstring&) {
        callOrder.emplace_back("open-db");
        return winclipboardx::Database::OpenInMemory();
    };
    hooks.createRuntimeServices = [&callOrder]() {
        callOrder.emplace_back("create-services");
        return std::make_unique<winclipboardx::RuntimeServices>();
    };
    hooks.startRuntimeServices =
        [&callOrder](winclipboardx::RuntimeServices&, const winclipboardx::RuntimeBootstrapPlan&, HWND) {
        callOrder.emplace_back("start-services");
        return true;
    };
    hooks.stopRuntimeServices = [&callOrder](winclipboardx::RuntimeServices&) {
        callOrder.emplace_back("stop-services");
    };
    hooks.createApplication = [&callOrder](HINSTANCE, const winclipboardx::RuntimeBootstrapPlan&) {
        callOrder.emplace_back("create-app");
        return std::unique_ptr<winclipboardx::Application>{};
    };

    CHECK(winclipboardx::RuntimeBootstrap(hooks).Run(nullptr) == 1);
    CHECK(callOrder == std::vector<std::string>{
                           "open-db", "create-services", "create-app", "stop-services"});
}

TEST_CASE("runtime bootstrap shuts down the initialized app when runtime services fail after window-ready init") {
    std::vector<std::string> callOrder;
    const auto hwnd = reinterpret_cast<HWND>(0x4007);

    auto hooks = HeadlessBootstrapHooks();
    hooks.dataDirectory = [] {
        return (std::filesystem::temp_directory_path() / L"runtime").wstring();
    };
    hooks.openDatabase = [&callOrder](const std::wstring&) {
        callOrder.emplace_back("open-db");
        return winclipboardx::Database::OpenInMemory();
    };
    hooks.createRuntimeServices = [&callOrder]() {
        callOrder.emplace_back("create-services");
        return std::make_unique<winclipboardx::RuntimeServices>();
    };
    hooks.startRuntimeServices = [&callOrder, hwnd](winclipboardx::RuntimeServices&,
                                                    const winclipboardx::RuntimeBootstrapPlan&,
                                                    HWND ownerWindow) {
        callOrder.emplace_back(ownerWindow == hwnd ? "start-services" : "start-services-bad");
        return false;
    };
    hooks.stopRuntimeServices = [&callOrder](winclipboardx::RuntimeServices&) {
        callOrder.emplace_back("stop-services");
    };
    hooks.createApplication = [&callOrder, hwnd](HINSTANCE, const winclipboardx::RuntimeBootstrapPlan& plan) {
        callOrder.emplace_back("create-app");

        auto appHooks = HeadlessApplicationHooks(hwnd);
        appHooks.onShutdown = [&callOrder](winclipboardx::Application&) {
            callOrder.emplace_back("shutdown-app");
        };

        return std::make_unique<winclipboardx::Application>(nullptr, plan.settings, appHooks);
    };
    hooks.initializeApplication = [&callOrder](winclipboardx::Application& application) {
        callOrder.emplace_back("init-app");
        return application.Initialize();
    };
    hooks.runApplication = [&callOrder](winclipboardx::Application&) {
        callOrder.emplace_back("run-app");
        return true;
    };

    CHECK(winclipboardx::RuntimeBootstrap(hooks).Run(nullptr) == 1);
    CHECK(callOrder == std::vector<std::string>{
                           "open-db",
                           "create-services",
                           "create-app",
                           "init-app",
                           "start-services",
                           "shutdown-app",
                           "stop-services"});
}

TEST_CASE("runtime bootstrap attaches controller-backed window content after runtime services start") {
    int rowCountSeen = -1;
    bool contentModelAttached = false;
    const auto hwnd = reinterpret_cast<HWND>(0x4011);

    winclipboardx::RuntimeServicesHooks runtimeServicesHooks;
    runtimeServicesHooks.openDatabase = [](const std::wstring&) {
        auto database = winclipboardx::Database::OpenInMemory();
        winclipboardx::HistoryRepository history(*database);
        history.InsertText(L"alpha", L"alpha", false, 100);
        history.InsertText(L"beta", L"beta", false, 200);
        return database;
    };

    auto hooks = HeadlessBootstrapHooks();
    hooks.dataDirectory = [] {
        return (std::filesystem::temp_directory_path() / L"runtime").wstring();
    };
    hooks.createRuntimeServices = [&runtimeServicesHooks]() {
        return std::make_unique<winclipboardx::RuntimeServices>(runtimeServicesHooks);
    };
    hooks.createApplication = [hwnd](HINSTANCE, const winclipboardx::RuntimeBootstrapPlan& plan) {
        return std::make_unique<winclipboardx::Application>(nullptr, plan.settings, HeadlessApplicationHooks(hwnd));
    };
    hooks.runApplication = [&rowCountSeen, &contentModelAttached](winclipboardx::Application& application) {
        rowCountSeen = application.WindowRowCount();
        contentModelAttached = application.HasWindowContentModel();
        return true;
    };

    CHECK(winclipboardx::RuntimeBootstrap(hooks).Run(nullptr) == 0);
    CHECK(contentModelAttached == true);
    CHECK(rowCountSeen == 2);
}

TEST_CASE("runtime bootstrap default lifecycle supports preview selection through the application message path") {
    int controlListSelection = 0;
    std::vector<winclipboardx::PreviewWindowShowRequest> previewShowRequests;
    const auto windowHandle = reinterpret_cast<HWND>(0x4012);
    const auto searchHandle = reinterpret_cast<HWND>(0x4013);
    const auto listHandle = reinterpret_cast<HWND>(0x4014);

    winclipboardx::RuntimeServicesHooks runtimeServicesHooks;
    runtimeServicesHooks.openDatabase = [](const std::wstring&) {
        auto database = winclipboardx::Database::OpenInMemory();
        winclipboardx::HistoryRepository history(*database);
        history.InsertImage(L"images\\original\\cat.png", L"images\\thumbs\\cat.png", L"image:cat", false, 200);
        history.InsertText(L"alpha", L"alpha", false, 300);
        return database;
    };
    runtimeServicesHooks.startClipboardWatcher = [](winclipboardx::ClipboardWatcher&,
                                                    winclipboardx::ClipboardWatcher::Callback) {
    };

    auto hooks = HeadlessBootstrapHooks();
    hooks.dataDirectory = [] {
        return (std::filesystem::temp_directory_path() / L"runtime").wstring();
    };
    hooks.createRuntimeServices = [&runtimeServicesHooks]() {
        return std::make_unique<winclipboardx::RuntimeServices>(runtimeServicesHooks);
    };
    hooks.createApplication = [&previewShowRequests, &controlListSelection, windowHandle, searchHandle, listHandle](
                                  HINSTANCE,
                                  const winclipboardx::RuntimeBootstrapPlan& plan) {
        winclipboardx::ApplicationHooks appHooks;
        appHooks.acquireSingleInstance = [] {
            return true;
        };
        appHooks.mainWindowHandle = [] {
            return static_cast<HWND>(nullptr);
        };
        appHooks.createTrayIcon = [](HWND) {
            return true;
        };
        appHooks.registerToggleHotkey = [](HWND, int, const std::wstring&) {
            return true;
        };
        appHooks.mainWindowPlatformHooks.createWindow = [windowHandle](HINSTANCE) {
            return windowHandle;
        };
        appHooks.mainWindowPlatformHooks.createChildControl =
            [searchHandle, listHandle](const winclipboardx::MainWindowChildControlRequest& request) {
                return request.className == L"EDIT" ? searchHandle : listHandle;
            };
        appHooks.mainWindowPlatformHooks.readListSelection = [&controlListSelection](HWND) {
            return controlListSelection;
        };
        appHooks.previewWindowCallbacks.onShow =
            [&previewShowRequests](const winclipboardx::PreviewWindowShowRequest& request) {
                previewShowRequests.push_back(request);
            };

        return std::make_unique<winclipboardx::Application>(nullptr, plan.settings, appHooks);
    };
    hooks.runApplication = [&previewShowRequests, &controlListSelection, listHandle](winclipboardx::Application& application) {
        CHECK(application.HasWindowContentModel() == true);
        CHECK(application.WindowHandle() == nullptr);
        CHECK(application.HandleTrayCommand(winclipboardx::TrayCommand::TogglePopup) == true);
        CHECK(previewShowRequests.empty());

        controlListSelection = 1;
        const auto exitMenuId = winclipboardx::TrayIcon().MenuIds().exitApplication;

        CHECK(application.ProcessWindowMessage(
                  WM_COMMAND,
                  MAKEWPARAM(exitMenuId, LBN_SELCHANGE),
                  reinterpret_cast<LPARAM>(listHandle)) == true);

        return true;
    };

    CHECK(winclipboardx::RuntimeBootstrap(hooks).Run(nullptr) == 0);
    REQUIRE(previewShowRequests.size() == 1);
    CHECK(previewShowRequests.back().imagePath == L"images\\original\\cat.png");
    CHECK(previewShowRequests.back().metrics.width == 320);
    CHECK(previewShowRequests.back().metrics.height == 240);
}

TEST_CASE("runtime bootstrap refreshes attached window rows after clipboard ingestion adds new history") {
    winclipboardx::RuntimeServices* runtimeServices = nullptr;
    std::vector<std::optional<std::wstring>> providedTexts{
        std::optional<std::wstring>(L"beta"),
    };
    std::vector<long long> timestamps{200};
    std::size_t textIndex = 0;
    std::size_t timestampIndex = 0;

    winclipboardx::RuntimeServicesHooks runtimeServicesHooks;
    runtimeServicesHooks.openDatabase = [](const std::wstring&) {
        auto database = winclipboardx::Database::OpenInMemory();
        winclipboardx::HistoryRepository history(*database);
        history.InsertText(L"alpha", L"alpha", false, 100);
        return database;
    };
    runtimeServicesHooks.startClipboardWatcher = [](winclipboardx::ClipboardWatcher& watcher,
                                                    winclipboardx::ClipboardWatcher::Callback onClipboardChanged) {
        watcher.Start(std::move(onClipboardChanged));
    };

    auto hooks = HeadlessBootstrapHooks();
    hooks.dataDirectory = [] {
        return (std::filesystem::temp_directory_path() / L"runtime").wstring();
    };
    hooks.createRuntimeServices = [&runtimeServicesHooks, &runtimeServices]() {
        auto services = std::make_unique<winclipboardx::RuntimeServices>(runtimeServicesHooks);
        runtimeServices = services.get();
        return services;
    };
    hooks.startRuntimeServices = [&providedTexts, &timestamps, &textIndex, &timestampIndex](
                                     winclipboardx::RuntimeServices& services,
                                     const winclipboardx::RuntimeBootstrapPlan&,
                                     HWND) {
        winclipboardx::RuntimeServicesOptions options;
        options.databasePath = L"ignored.db";
        options.clipboardCapture.readText = [&]() { return providedTexts.at(textIndex++); };
        options.clipboardCapture.now = [&]() { return timestamps.at(timestampIndex++); };
        return services.Start(options);
    };
    hooks.createApplication = [](HINSTANCE, const winclipboardx::RuntimeBootstrapPlan& plan) {
        return std::make_unique<winclipboardx::Application>(nullptr, plan.settings,
                                                            HeadlessApplicationHooks(reinterpret_cast<HWND>(0x4015)));
    };
    hooks.runApplication = [&runtimeServices](winclipboardx::Application& application) {
        REQUIRE(runtimeServices != nullptr);
        CHECK(application.WindowRowCount() == 1);

        runtimeServices->Clipboard().NotifyClipboardChanged();

        CHECK(application.WindowRowCount() == 2);
        return true;
    };

    CHECK(winclipboardx::RuntimeBootstrap(hooks).Run(nullptr) == 0);
}

TEST_CASE("runtime bootstrap default lifecycle honors ignore_duplicates when capturing clipboard changes") {
    winclipboardx::RuntimeServices* runtimeServices = nullptr;
    std::vector<std::optional<std::wstring>> providedTexts{
        std::optional<std::wstring>(L"Alpha"),
        std::optional<std::wstring>(L"ALPHA"),
    };
    std::vector<long long> timestamps{100, 200};
    std::size_t textIndex = 0;
    std::size_t timestampIndex = 0;
    bool configuredReplaceRecentDuplicates = true;

    winclipboardx::RuntimeServicesHooks runtimeServicesHooks;
    runtimeServicesHooks.startClipboardWatcher = [](winclipboardx::ClipboardWatcher& watcher,
                                                    winclipboardx::ClipboardWatcher::Callback onClipboardChanged) {
        watcher.Start(std::move(onClipboardChanged));
    };

    auto hooks = HeadlessBootstrapHooks();
    hooks.dataDirectory = [] {
        return (std::filesystem::temp_directory_path() / L"runtime").wstring();
    };
    hooks.loadSettings = [](const std::wstring&) {
        auto settings = winclipboardx::Settings::Defaults();
        settings.ignoreDuplicates = false;
        return settings;
    };
    hooks.openDatabase = [](const std::wstring&) {
        return winclipboardx::Database::OpenInMemory();
    };
    hooks.configureRuntimeServicesOptions = [&providedTexts,
                                             &timestamps,
                                             &textIndex,
                                             &timestampIndex,
                                             &configuredReplaceRecentDuplicates](
                                                winclipboardx::RuntimeServicesOptions& options,
                                                const winclipboardx::RuntimeBootstrapPlan&) {
        configuredReplaceRecentDuplicates = options.clipboardCapture.replaceRecentDuplicates;
        options.clipboardCapture.readText = [&]() { return providedTexts.at(textIndex++); };
        options.clipboardCapture.now = [&]() { return timestamps.at(timestampIndex++); };
    };
    hooks.createRuntimeServices = [&runtimeServicesHooks, &runtimeServices]() {
        auto services = std::make_unique<winclipboardx::RuntimeServices>(runtimeServicesHooks);
        runtimeServices = services.get();
        return services;
    };
    hooks.createApplication = [](HINSTANCE, const winclipboardx::RuntimeBootstrapPlan& plan) {
        return std::make_unique<winclipboardx::Application>(nullptr, plan.settings, HeadlessApplicationHooks(nullptr));
    };
    hooks.runApplication = [&runtimeServices](winclipboardx::Application& application) {
        REQUIRE(runtimeServices != nullptr);
        REQUIRE(runtimeServices->DatabaseHandle() != nullptr);

        runtimeServices->Clipboard().NotifyClipboardChanged();
        runtimeServices->Clipboard().NotifyClipboardChanged();

        winclipboardx::HistoryRepository history(*runtimeServices->DatabaseHandle());
        const auto page = history.ListPage(0, 10, L"");
        REQUIRE(page.size() == 2);
        CHECK(page[0].textContent == L"ALPHA");
        CHECK(page[1].textContent == L"Alpha");
        CHECK(application.WindowRowCount() == 2);
        return true;
    };

    CHECK(winclipboardx::RuntimeBootstrap(hooks).Run(nullptr) == 0);
    CHECK(configuredReplaceRecentDuplicates == false);
}

TEST_CASE("runtime bootstrap default lifecycle trims clipboard history to the configured limit") {
    winclipboardx::RuntimeServices* runtimeServices = nullptr;
    std::vector<std::optional<std::wstring>> providedTexts{
        std::optional<std::wstring>(L"Alpha"),
        std::optional<std::wstring>(L"Beta"),
        std::optional<std::wstring>(L"Gamma"),
    };
    std::vector<long long> timestamps{100, 200, 300};
    std::size_t textIndex = 0;
    std::size_t timestampIndex = 0;
    unsigned int configuredHistoryLimit = 0U;

    winclipboardx::RuntimeServicesHooks runtimeServicesHooks;
    runtimeServicesHooks.startClipboardWatcher = [](winclipboardx::ClipboardWatcher& watcher,
                                                    winclipboardx::ClipboardWatcher::Callback onClipboardChanged) {
        watcher.Start(std::move(onClipboardChanged));
    };

    auto hooks = HeadlessBootstrapHooks();
    hooks.dataDirectory = [] {
        return (std::filesystem::temp_directory_path() / L"runtime").wstring();
    };
    hooks.loadSettings = [](const std::wstring&) {
        auto settings = winclipboardx::Settings::Defaults();
        settings.historyLimit = 2U;
        return settings;
    };
    hooks.openDatabase = [](const std::wstring&) {
        return winclipboardx::Database::OpenInMemory();
    };
    hooks.configureRuntimeServicesOptions = [&providedTexts,
                                             &timestamps,
                                             &textIndex,
                                             &timestampIndex,
                                             &configuredHistoryLimit](
                                                winclipboardx::RuntimeServicesOptions& options,
                                                const winclipboardx::RuntimeBootstrapPlan&) {
        configuredHistoryLimit = options.clipboardCapture.historyLimit;
        options.clipboardCapture.readText = [&]() { return providedTexts.at(textIndex++); };
        options.clipboardCapture.now = [&]() { return timestamps.at(timestampIndex++); };
    };
    hooks.createRuntimeServices = [&runtimeServicesHooks, &runtimeServices]() {
        auto services = std::make_unique<winclipboardx::RuntimeServices>(runtimeServicesHooks);
        runtimeServices = services.get();
        return services;
    };
    hooks.createApplication = [](HINSTANCE, const winclipboardx::RuntimeBootstrapPlan& plan) {
        return std::make_unique<winclipboardx::Application>(nullptr, plan.settings, HeadlessApplicationHooks(nullptr));
    };
    hooks.runApplication = [&runtimeServices](winclipboardx::Application& application) {
        REQUIRE(runtimeServices != nullptr);
        REQUIRE(runtimeServices->DatabaseHandle() != nullptr);

        runtimeServices->Clipboard().NotifyClipboardChanged();
        runtimeServices->Clipboard().NotifyClipboardChanged();
        runtimeServices->Clipboard().NotifyClipboardChanged();

        winclipboardx::HistoryRepository history(*runtimeServices->DatabaseHandle());
        const auto page = history.ListPage(0, 10, L"");
        REQUIRE(page.size() == 2);
        CHECK(page[0].textContent == L"Gamma");
        CHECK(page[1].textContent == L"Beta");
        CHECK(application.WindowRowCount() == 2);
        return true;
    };

    CHECK(winclipboardx::RuntimeBootstrap(hooks).Run(nullptr) == 0);
    CHECK(configuredHistoryLimit == 2U);
}

TEST_CASE("runtime bootstrap routes WM_CLIPBOARDUPDATE through application into runtime services by default") {
    std::vector<std::optional<std::wstring>> providedTexts{
        std::optional<std::wstring>(L"beta"),
    };
    std::vector<long long> timestamps{200};
    std::size_t textIndex = 0;
    std::size_t timestampIndex = 0;
    const auto hwnd = reinterpret_cast<HWND>(0x4016);
    winclipboardx::RuntimeServices* runtimeServices = nullptr;

    winclipboardx::RuntimeServicesHooks runtimeServicesHooks;
    runtimeServicesHooks.openDatabase = [](const std::wstring&) {
        auto database = winclipboardx::Database::OpenInMemory();
        winclipboardx::HistoryRepository history(*database);
        history.InsertText(L"alpha", L"alpha", false, 100);
        return database;
    };

    auto hooks = HeadlessBootstrapHooks();
    hooks.dataDirectory = [] {
        return (std::filesystem::temp_directory_path() / L"runtime").wstring();
    };
    hooks.createRuntimeServices = [&runtimeServicesHooks, &runtimeServices]() {
        auto services = std::make_unique<winclipboardx::RuntimeServices>(runtimeServicesHooks);
        runtimeServices = services.get();
        return services;
    };
    hooks.startRuntimeServices = [&providedTexts, &timestamps, &textIndex, &timestampIndex](
                                     winclipboardx::RuntimeServices& services,
                                     const winclipboardx::RuntimeBootstrapPlan&,
                                     HWND ownerWindow) {
        winclipboardx::RuntimeServicesOptions options;
        options.databasePath = L"ignored.db";
        options.clipboardMessageWindow = ownerWindow;
        options.clipboardCapture.readText = [&]() { return providedTexts.at(textIndex++); };
        options.clipboardCapture.now = [&]() { return timestamps.at(timestampIndex++); };
        return services.Start(options);
    };
    hooks.createApplication = [hwnd](HINSTANCE, const winclipboardx::RuntimeBootstrapPlan& plan) {
        return std::make_unique<winclipboardx::Application>(nullptr, plan.settings, HeadlessApplicationHooks(hwnd));
    };
    hooks.runApplication = [&runtimeServices, hwnd](winclipboardx::Application& application) {
        REQUIRE(runtimeServices != nullptr);
        CHECK(runtimeServices->Clipboard().IsRunning() == true);
        CHECK(runtimeServices->Clipboard().UsesMessageWindow() == true);
        CHECK(runtimeServices->Clipboard().MessageWindow() == hwnd);
        CHECK(runtimeServices->Clipboard().ClipboardUpdateMessage() == WM_CLIPBOARDUPDATE);
        CHECK(application.WindowRowCount() == 1);

        CHECK(application.ProcessWindowMessage(WM_CLIPBOARDUPDATE, 0, 0) == true);
        runtimeServices->Storage().WaitForIdle();
        CHECK(application.ProcessWindowMessage(runtimeServices->ClipboardCaptureCompletedMessage(), 0, 0) == true);
        CHECK(application.WindowRowCount() == 2);
        return true;
    };

    CHECK(winclipboardx::RuntimeBootstrap(hooks).Run(nullptr) == 0);
}

TEST_CASE("runtime bootstrap reports an invalid data directory before settings or database access") {
    for (const auto* invalid : {L"", L"relative"}) {
        auto hooks = HeadlessBootstrapHooks();
        hooks.dataDirectory = [invalid] { return invalid; };
        bool accessed = false;
        hooks.loadSettings = [&](const std::wstring&) { accessed = true; return winclipboardx::Settings::Defaults(); };
        hooks.prepareDatabase = [&](const std::wstring&) { accessed = true; return false; };
        std::wstring message;
        hooks.showMessage = [&](const std::wstring& text, const std::wstring&) { message = text; };
        CHECK(winclipboardx::Application::RunEntryPoint(nullptr, hooks) == 1);
        CHECK_FALSE(accessed);
        CHECK(message.find(L"LocalAppData") != std::wstring::npos);
    }
}

TEST_CASE("runtime bootstrap fails safely when startup prerequisites fail") {
    bool applicationCreated = false;
    bool databasePrepared = false;

    auto hooks = HeadlessBootstrapHooks();
    hooks.dataDirectory = [] {
        return (std::filesystem::temp_directory_path() / L"runtime").wstring();
    };
    hooks.prepareDatabase = [&databasePrepared](const std::wstring&) {
        databasePrepared = true;
        return false;
    };
    hooks.createApplication = [&applicationCreated](HINSTANCE, const winclipboardx::RuntimeBootstrapPlan& plan) {
        applicationCreated = true;
        return std::make_unique<winclipboardx::Application>(nullptr, plan.settings, winclipboardx::ApplicationHooks{});
    };

    CHECK(winclipboardx::RuntimeBootstrap(hooks).Run(nullptr) == 1);
    CHECK(databasePrepared == true);
    CHECK(applicationCreated == false);

    auto throwingHooks = HeadlessBootstrapHooks();
    throwingHooks.dataDirectory = [] {
        return (std::filesystem::temp_directory_path() / L"runtime").wstring();
    };
    throwingHooks.loadSettings = [](const std::wstring&) -> winclipboardx::Settings {
        throw std::runtime_error("boom");
    };

    CHECK(winclipboardx::RuntimeBootstrap(throwingHooks).Run(nullptr) == 1);
}
