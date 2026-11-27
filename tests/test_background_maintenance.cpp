#include <doctest/doctest.h>

#include "app/Application.h"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <future>
#include <thread>
#include <utility>

namespace {
using namespace winclipboardx;
using namespace std::chrono_literals;

struct MaintenanceEnvironment {
    std::filesystem::path root = std::filesystem::temp_directory_path() /
        (L"winclipboardx-background-maintenance-" + std::to_wstring(::GetCurrentProcessId()) + L"-" +
         std::to_wstring(std::chrono::steady_clock::now().time_since_epoch().count()));
    HWND window = ::CreateWindowExW(0, L"STATIC", nullptr, 0, 0, 0, 0, 0,
        HWND_MESSAGE, nullptr, ::GetModuleHandleW(nullptr), nullptr);

    ~MaintenanceEnvironment() {
        if (window != nullptr) ::DestroyWindow(window);
        std::error_code error;
        std::filesystem::remove_all(root, error);
    }
};

struct ShutdownOnExit {
    Application& application;
    ~ShutdownOnExit() { application.Shutdown(); }
};

ApplicationHooks MaintenanceHooks(HWND window) {
    ApplicationHooks hooks;
    hooks.acquireSingleInstance = [] { return true; };
    hooks.createMainWindow = [](HINSTANCE) { return true; };
    hooks.mainWindowHandle = [window] { return window; };
    hooks.trayIconCallbacks.shellNotifyIcon = [](const TrayIconShellRequest&) { return true; };
    hooks.registerToggleHotkey = [](HWND, int, const std::wstring&) { return true; };
    hooks.showMessage = [](const std::wstring&, const std::wstring&) {};
    return hooks;
}

bool DispatchMaintenanceCompletion(HWND window) {
    constexpr auto ready = Application::kMaintenanceReadyMessage;
    const auto deadline = std::chrono::steady_clock::now() + 3s;
    MSG message{};
    while (!::PeekMessageW(&message, window, ready, ready, PM_REMOVE)) {
        const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
        if (remaining <= 0ms ||
            ::MsgWaitForMultipleObjects(0, nullptr, FALSE, static_cast<DWORD>(remaining.count()), QS_POSTMESSAGE) !=
                WAIT_OBJECT_0) {
            return false;
        }
    }
    if (message.message != ready) {
        if (message.message == WM_QUIT) ::PostQuitMessage(static_cast<int>(message.wParam));
        return false;
    }
    ::DispatchMessageW(&message);
    return true;
}
}  // namespace

TEST_CASE("background database export runs off the UI and completes on the UI thread") {
    MaintenanceEnvironment env;
    REQUIRE(env.window != nullptr);
    const auto exportDirectory = (env.root / L"export").wstring();
    auto hooks = MaintenanceHooks(env.window);
    hooks.settingsDialogShowHandler = [&](const SettingsDialogIntent&, SettingsDialogState& state) {
        state.requestDatabaseExport = true;
        state.exportDirectoryPath = exportDirectory;
        return true;
    };
    const auto uiThread = std::this_thread::get_id();
    std::atomic<int> completions{0};
    hooks.showMessage = [&](const std::wstring& message, const std::wstring& title) {
        CHECK((std::this_thread::get_id() == uiThread));
        CHECK(title == L"WinClipboardX Data Maintenance");
        CHECK(message == L"Synthetic export completed.");
        ++completions;
    };
    std::promise<std::pair<std::thread::id, std::wstring>> entered;
    auto invocation = entered.get_future();
    std::promise<void> release;
    auto released = release.get_future();
    auto settings = Settings::Defaults();
    settings.uiLanguage = L"en";
    Application application(nullptr, settings, std::move(hooks));
    ShutdownOnExit shutdown{application};
    application.SetSettingsPath((env.root / L"settings.json").wstring());
    application.SetDataMaintenanceHandlers([&](const std::wstring& directory) {
        entered.set_value({std::this_thread::get_id(), directory});
        (void)released.wait_for(3s);
        return DatabaseExportResult{true, directory + L"\\backup.db", L"Synthetic export completed."};
    }, {}, {});
    REQUIRE(application.Initialize());
    application.EnableBackgroundMaintenance();
    REQUIRE(application.HandleTrayCommand(TrayCommand::OpenSettings));
    REQUIRE(invocation.wait_for(3s) == std::future_status::ready);
    const auto [workerThread, requestedDirectory] = invocation.get();
    CHECK((workerThread != uiThread));
    CHECK(requestedDirectory == exportDirectory);
    CHECK(completions.load() == 0);
    release.set_value();
    REQUIRE(DispatchMaintenanceCompletion(env.window));
    CHECK(completions.load() == 1);
}

TEST_CASE("shutdown cancels background image cleanup before joining its worker") {
    MaintenanceEnvironment env;
    REQUIRE(env.window != nullptr);
    auto hooks = MaintenanceHooks(env.window);
    hooks.settingsDialogShowHandler = [](const SettingsDialogIntent&, SettingsDialogState& state) {
        state.requestImageCleanup = true;
        return true;
    };
    std::promise<void> entered;
    auto started = entered.get_future();
    std::promise<bool> observedCancellation;
    auto canceled = observedCancellation.get_future();
    Application application(nullptr, Settings::Defaults(), std::move(hooks));
    ShutdownOnExit shutdown{application};
    application.SetSettingsPath((env.root / L"settings.json").wstring());
    const auto cancel = application.MaintenanceCancellationCheck();
    application.SetDataMaintenanceHandlers({}, {}, [&, cancel] {
        entered.set_value();
        const auto deadline = std::chrono::steady_clock::now() + 3s;
        while (std::chrono::steady_clock::now() < deadline && !cancel())
            std::this_thread::sleep_for(1ms);
        observedCancellation.set_value(cancel());
        return ImageCleanupResult{};
    });
    REQUIRE(application.Initialize());
    application.EnableBackgroundMaintenance();
    REQUIRE(application.HandleTrayCommand(TrayCommand::OpenSettings));
    REQUIRE(started.wait_for(3s) == std::future_status::ready);
    CHECK_FALSE(cancel());
    application.Shutdown();
    REQUIRE(canceled.wait_for(0s) == std::future_status::ready);
    CHECK(canceled.get());
}
