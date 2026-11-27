#include <atomic>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <doctest/doctest.h>

#include "app/Application.h"
#include "app/RuntimeBootstrap.h"

namespace {

winclipboardx::SingleInstanceHooks PrivateMutexHooks() {
    static std::atomic<unsigned> nextId{0};
    winclipboardx::SingleInstanceHooks hooks;
    hooks.legacyMutexName = L"Local\\WinClipboardX.px1593." + std::to_wstring(::GetCurrentProcessId()) +
        L"." + std::to_wstring(nextId++);
    return hooks;
}

std::wstring OwnershipMutexName(const winclipboardx::SingleInstanceHooks& hooks) {
    return hooks.legacyMutexName + L".Ownership";
}

using MutexHandle = std::unique_ptr<void, decltype(&::CloseHandle)>;

}  // namespace

TEST_CASE("px1593 a denied single-instance acquire is never cached as ownership") {
    bool available = false;
    int attempts = 0;
    int releases = 0;
    {
        winclipboardx::SingleInstance instance({[&] { ++attempts; return available; }, [&] { ++releases; }});
        CHECK_FALSE(instance.Acquire());
        CHECK_FALSE(instance.Acquire());
        CHECK_FALSE(instance.IsHeld());
        instance.Release();
        CHECK(releases == 0);

        available = true;
        CHECK(instance.Acquire());
        CHECK(instance.Acquire());
        CHECK(instance.IsHeld());
        CHECK(attempts == 3);
        instance.Release();
        CHECK_FALSE(instance.IsHeld());
    }
    CHECK(releases == 1);
}

TEST_CASE("px1593 a denied contender's open handle does not block the next mutex owner") {
    const auto hooks = PrivateMutexHooks();
    const auto ownershipName = OwnershipMutexName(hooks);
    winclipboardx::SingleInstance owner(hooks);
    REQUIRE(owner.Acquire());
    REQUIRE(owner.Acquire());  // Idempotent; the owner should only have to release once.

    MutexHandle lingering(nullptr, &::CloseHandle);
    bool contenderAcquired = false;
    std::thread([&] {
        // Keep a non-owning reference alive past the denied acquire and the owner's release.
        lingering.reset(::OpenMutexW(SYNCHRONIZE, FALSE, ownershipName.c_str()));
        winclipboardx::SingleInstance contender(hooks);
        contenderAcquired = contender.Acquire();
    }).join();
    REQUIRE(lingering.get() != nullptr);
    CHECK_FALSE(contenderAcquired);

    owner.Release();
    CHECK_FALSE(owner.IsHeld());
    bool successorAcquired = false;
    std::thread([&] {
        winclipboardx::SingleInstance successor(hooks);
        successorAcquired = successor.Acquire();
    }).join();
    CHECK(successorAcquired);
}

TEST_CASE("px1593 startup acquires an abandoned mutex") {
    const auto hooks = PrivateMutexHooks();
    const auto ownershipName = OwnershipMutexName(hooks);
    MutexHandle abandoned(nullptr, &::CloseHandle);
    bool createdAndOwned = false;
    std::thread([&] {
        const auto mutex = ::CreateMutexW(nullptr, TRUE, ownershipName.c_str());
        createdAndOwned = mutex != nullptr && ::GetLastError() != ERROR_ALREADY_EXISTS;
        abandoned.reset(mutex);
        // Exit without releasing ownership, but keep the named object alive.
    }).join();
    REQUIRE(createdAndOwned);

    winclipboardx::SingleInstance successor(hooks);
    CHECK(successor.Acquire());
    CHECK(successor.IsHeld());
}

TEST_CASE("px1593 startup rejects an unowned legacy mutex marker") {
    const auto hooks = PrivateMutexHooks();
    MutexHandle legacy(::CreateMutexW(nullptr, FALSE, hooks.legacyMutexName.c_str()), &::CloseHandle);
    REQUIRE(legacy.get() != nullptr);
    // Keep the arbitration object alive so failure must release its ownership, not just close a handle.
    const MutexHandle arbitration(::CreateMutexW(nullptr, FALSE, OwnershipMutexName(hooks).c_str()), &::CloseHandle);
    REQUIRE(arbitration.get() != nullptr);

    winclipboardx::SingleInstance contender(hooks);
    CHECK_FALSE(contender.Acquire());
    CHECK_FALSE(contender.IsHeld());
    legacy.reset();

    bool successorAcquired = false;
    std::thread([&] {
        winclipboardx::SingleInstance successor(hooks);
        successorAcquired = successor.Acquire();
    }).join();
    CHECK(successorAcquired);
}

TEST_CASE("px1593 legacy startup sees the new instance's marker until release") {
    const auto hooks = PrivateMutexHooks();
    winclipboardx::SingleInstance owner(hooks);
    REQUIRE(owner.Acquire());
    {
        const auto marker = ::CreateMutexW(nullptr, FALSE, hooks.legacyMutexName.c_str());
        const auto status = ::GetLastError();
        const MutexHandle legacyAttempt(marker, &::CloseHandle);
        REQUIRE(legacyAttempt.get() != nullptr);
        CHECK(status == ERROR_ALREADY_EXISTS);
    }

    owner.Release();
    const auto marker = ::CreateMutexW(nullptr, FALSE, hooks.legacyMutexName.c_str());
    const auto status = ::GetLastError();
    const MutexHandle legacyAttempt(marker, &::CloseHandle);
    REQUIRE(legacyAttempt.get() != nullptr);
    CHECK(status != ERROR_ALREADY_EXISTS);
}

TEST_CASE("application run tears down shell integrations after a headless exit request") {
    std::vector<std::string> callOrder;
    bool trayRemoved = false;
    HWND unregisteredOwner = nullptr;
    int unregisteredId = 0;
    const auto hwnd = reinterpret_cast<HWND>(0x1601);

    winclipboardx::ApplicationHooks hooks;
    hooks.acquireSingleInstance = [&callOrder]() {
        callOrder.emplace_back("single");
        return true;
    };
    hooks.mainWindowPlatformHooks.createWindow = [&callOrder, hwnd](HINSTANCE) {
        callOrder.emplace_back("window");
        return hwnd;
    };
    hooks.trayIconCallbacks.installIcon = [&callOrder, hwnd](
                                              const winclipboardx::TrayIconCreateRequest& request) {
        callOrder.emplace_back(request.ownerWindow == hwnd ? "tray" : "tray-bad");
        return true;
    };
    hooks.trayIconCallbacks.removeIcon = [&callOrder, &trayRemoved, hwnd](
                                             const winclipboardx::TrayIconCreateRequest& request) {
        trayRemoved = request.ownerWindow == hwnd;
        callOrder.emplace_back("remove");
    };
    hooks.hotkeyManagerCallbacks.registerHotkey =
        [&callOrder, hwnd](HWND ownerWindow, int id, UINT modifiers, UINT virtualKey) {
            callOrder.emplace_back(ownerWindow == hwnd &&
                                           id == winclipboardx::Application::kToggleHotkeyId &&
                                           modifiers == static_cast<UINT>(MOD_WIN) &&
                                           virtualKey == static_cast<UINT>('V')
                                       ? "register"
                                       : "register-bad");
            return true;
        };
    hooks.hotkeyManagerCallbacks.unregisterHotkey =
        [&callOrder, &unregisteredOwner, &unregisteredId](HWND ownerWindow, int id) {
            unregisteredOwner = ownerWindow;
            unregisteredId = id;
            callOrder.emplace_back("unregister");
        };
    hooks.requestExit = [&callOrder]() {
        callOrder.emplace_back("request-exit");
    };
    hooks.runLoop = [&callOrder](winclipboardx::Application& app) {
        callOrder.emplace_back("loop");
        CHECK(app.ExitRequested() == false);
        CHECK(app.HandleTrayCommand(winclipboardx::TrayCommand::ExitApplication) == true);
        return true;
    };
    hooks.onShutdown = [&callOrder](winclipboardx::Application&) {
        callOrder.emplace_back("shutdown");
    };

    winclipboardx::Application app(nullptr, winclipboardx::Settings::Defaults(), hooks);

    CHECK(app.Run() == true);
    CHECK(app.ExitRequested() == true);
    CHECK(trayRemoved == true);
    CHECK(unregisteredOwner == hwnd);
    CHECK(unregisteredId == winclipboardx::Application::kToggleHotkeyId);
    CHECK(callOrder ==
          std::vector<std::string>{"single",      "window", "tray",     "register", "loop",
                                   "request-exit", "unregister", "remove", "shutdown"});
    CHECK(app.ProcessWindowMessage(WM_HOTKEY, winclipboardx::Application::kToggleHotkeyId, 0) ==
          false);
}

TEST_CASE("application exposes its usable window handle after headless initialization") {
    const auto hwnd = reinterpret_cast<HWND>(0x1605);

    winclipboardx::ApplicationHooks hooks;
    hooks.acquireSingleInstance = [] {
        return true;
    };
    hooks.createMainWindow = [](HINSTANCE) {
        return true;
    };
    hooks.mainWindowHandle = [hwnd] {
        return hwnd;
    };
    hooks.createTrayIcon = [hwnd](HWND ownerWindow) {
        return ownerWindow == hwnd;
    };
    hooks.registerToggleHotkey = [hwnd](HWND ownerWindow, int, const std::wstring&) {
        return ownerWindow == hwnd;
    };

    winclipboardx::Application app(nullptr, winclipboardx::Settings::Defaults(), hooks);

    REQUIRE(app.Initialize() == true);
    CHECK(app.WindowHandle() == hwnd);

    app.Shutdown();
}

TEST_CASE("application entrypoint routes runtime bootstrap through the run lifecycle") {
    bool databasePrepared = false;
    bool runLoopVisited = false;
    bool requestExitSeen = false;
    bool shutdownSeen = false;
    bool trayRemoved = false;
    HWND unregisteredOwner = nullptr;
    int unregisteredId = 0;
    const auto hwnd = reinterpret_cast<HWND>(0x1602);

    winclipboardx::RuntimeBootstrapHooks hooks;
    hooks.singleInstance.acquire = [] { return true; };
    hooks.dataDirectory = [] {
        return (std::filesystem::temp_directory_path() / L"lifecycle").wstring();
    };
    hooks.prepareDatabase = [&databasePrepared](const std::wstring& databasePath) {
        databasePrepared = databasePath == std::filesystem::temp_directory_path() / L"lifecycle" / L"WinClipboardX.db";
        return true;
    };
    hooks.createApplication = [&](HINSTANCE, const winclipboardx::RuntimeBootstrapPlan& plan) {
        CHECK(plan.settings.toggleHotkey == winclipboardx::Settings::Defaults().toggleHotkey);

        winclipboardx::ApplicationHooks appHooks;
        appHooks.mainWindowPlatformHooks.createWindow = [hwnd](HINSTANCE) {
            return hwnd;
        };
        appHooks.trayIconCallbacks.installIcon = [](const winclipboardx::TrayIconCreateRequest&) {
            return true;
        };
        appHooks.trayIconCallbacks.removeIcon = [&trayRemoved](const winclipboardx::TrayIconCreateRequest&) {
            trayRemoved = true;
        };
        appHooks.hotkeyManagerCallbacks.registerHotkey = [](HWND, int, UINT, UINT) {
            return true;
        };
        appHooks.hotkeyManagerCallbacks.unregisterHotkey =
            [&unregisteredOwner, &unregisteredId](HWND ownerWindow, int id) {
                unregisteredOwner = ownerWindow;
                unregisteredId = id;
            };
        appHooks.requestExit = [&requestExitSeen]() {
            requestExitSeen = true;
        };
        appHooks.runLoop = [&runLoopVisited](winclipboardx::Application& application) {
            runLoopVisited = true;
            return application.HandleTrayCommand(winclipboardx::TrayCommand::ExitApplication);
        };
        appHooks.onShutdown = [&shutdownSeen](winclipboardx::Application&) {
            shutdownSeen = true;
        };

        return std::make_unique<winclipboardx::Application>(nullptr, plan.settings, appHooks);
    };

    CHECK(winclipboardx::Application::RunEntryPoint(nullptr, hooks) == 0);
    CHECK(databasePrepared == true);
    CHECK(runLoopVisited == true);
    CHECK(requestExitSeen == true);
    CHECK(shutdownSeen == true);
    CHECK(trayRemoved == true);
    CHECK(unregisteredOwner == hwnd);
    CHECK(unregisteredId == winclipboardx::Application::kToggleHotkeyId);
}
