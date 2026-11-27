#include <doctest/doctest.h>
#include "core/ContentFingerprint.h"

#include <filesystem>
#include "app/Application.h"
#include "app/RuntimeBootstrap.h"
#include "app/RuntimeServices.h"
#include "storage/HistoryRepository.h"

#include <chrono>
#include <condition_variable>
#include <future>
#include <mutex>
#include <vector>

namespace {

using namespace std::chrono_literals;

struct FakeClipboardListenerRegistration {
    bool allowRegister = true;
    std::vector<HWND> registeredWindows;
    std::vector<HWND> unregisteredWindows;

    winclipboardx::ClipboardWatcher::MessageWindowHooks MakeHooks() {
        return {
            [this](HWND window) {
                registeredWindows.push_back(window);
                return allowRegister;
            },
            [this](HWND window) { unregisteredWindows.push_back(window); }
        };
    }
};

winclipboardx::ApplicationHooks HeadlessApplicationHooks(HWND mainWindow = reinterpret_cast<HWND>(0x4140)) {
    winclipboardx::ApplicationHooks appHooks;
    appHooks.acquireSingleInstance = [] { return true; };
    appHooks.createMainWindow = [](HINSTANCE) { return true; };
    appHooks.mainWindowHandle = [mainWindow] { return mainWindow; };
    appHooks.createTrayIcon = [](HWND) { return true; };
    appHooks.registerToggleHotkey = [](HWND, int, const std::wstring&) { return true; };
    return appHooks;
}

}  // namespace

TEST_CASE("clipboard watcher registers and unregisters message-window listeners through injected hooks") {
    winclipboardx::ClipboardWatcher watcher;
    FakeClipboardListenerRegistration registration;
    int notifications = 0;

    const auto messageWindow = reinterpret_cast<HWND>(0x4141);

    watcher.SetMessageWindowHooks(registration.MakeHooks());

    REQUIRE(watcher.StartMessageWindow(messageWindow, [&] { ++notifications; }) == true);
    CHECK(registration.registeredWindows == std::vector<HWND>{messageWindow});
    CHECK(watcher.IsRunning() == true);
    CHECK(watcher.UsesMessageWindow() == true);
    CHECK(watcher.MessageWindow() == messageWindow);
    CHECK(watcher.RouteWindowMessage(messageWindow, WM_CLIPBOARDUPDATE) == true);
    CHECK(notifications == 1);

    watcher.Stop();

    CHECK(registration.unregisteredWindows == std::vector<HWND>{messageWindow});
    CHECK(watcher.IsRunning() == false);
}

TEST_CASE("runtime services start a default message-window clipboard watcher when a runtime window is available") {
    winclipboardx::RuntimeServicesHooks hooks;
    hooks.openDatabase = [](const std::wstring&) {
        return winclipboardx::Database::OpenInMemory();
    };

    winclipboardx::RuntimeServices services(hooks);
    FakeClipboardListenerRegistration registration;
    int notifications = 0;

    const auto messageWindow = reinterpret_cast<HWND>(0x5252);

    services.Clipboard().SetMessageWindowHooks(registration.MakeHooks());

    winclipboardx::RuntimeServicesOptions options;
    options.databasePath = L"ignored.db";
    options.clipboardMessageWindow = messageWindow;
    options.onClipboardChanged = [&] { ++notifications; };

    REQUIRE(services.Start(options) == true);
    CHECK(registration.registeredWindows == std::vector<HWND>{messageWindow});
    CHECK(services.Clipboard().IsRunning() == true);
    CHECK(services.Clipboard().UsesMessageWindow() == true);
    CHECK(services.Clipboard().MessageWindow() == messageWindow);
    CHECK(services.Clipboard().ClipboardUpdateMessage() == WM_CLIPBOARDUPDATE);

    CHECK(services.Clipboard().RouteWindowMessage(messageWindow, WM_CLIPBOARDUPDATE) == true);
    CHECK(notifications == 1);

    services.Stop();

    CHECK(registration.unregisteredWindows == std::vector<HWND>{messageWindow});
}

TEST_CASE("runtime services prefer message-window watcher startup over headless hooks when a runtime window exists") {
    int headlessStartCalls = 0;

    winclipboardx::RuntimeServicesHooks hooks;
    hooks.openDatabase = [](const std::wstring&) {
        return winclipboardx::Database::OpenInMemory();
    };
    hooks.startClipboardWatcher =
        [&headlessStartCalls](winclipboardx::ClipboardWatcher& watcher,
                              winclipboardx::ClipboardWatcher::Callback onClipboardChanged) {
            ++headlessStartCalls;
            watcher.Start(std::move(onClipboardChanged));
        };

    winclipboardx::RuntimeServices services(hooks);
    FakeClipboardListenerRegistration registration;
    int notifications = 0;

    const auto messageWindow = reinterpret_cast<HWND>(0x5353);

    services.Clipboard().SetMessageWindowHooks(registration.MakeHooks());

    winclipboardx::RuntimeServicesOptions options;
    options.databasePath = L"ignored.db";
    options.clipboardMessageWindow = messageWindow;
    options.onClipboardChanged = [&] { ++notifications; };

    REQUIRE(services.Start(options) == true);
    CHECK(headlessStartCalls == 0);
    CHECK(registration.registeredWindows == std::vector<HWND>{messageWindow});
    CHECK(services.Clipboard().IsRunning() == true);
    CHECK(services.Clipboard().UsesMessageWindow() == true);
    CHECK(services.Clipboard().MessageWindow() == messageWindow);

    CHECK(services.Clipboard().RouteWindowMessage(messageWindow, WM_CLIPBOARDUPDATE) == true);
    CHECK(notifications == 1);

    services.Stop();

    CHECK(registration.unregisteredWindows == std::vector<HWND>{messageWindow});
}

TEST_CASE("runtime services do not fall back to a headless watcher hook when message-window registration fails") {
    int headlessStartCalls = 0;

    winclipboardx::RuntimeServicesHooks hooks;
    hooks.openDatabase = [](const std::wstring&) {
        return winclipboardx::Database::OpenInMemory();
    };
    hooks.startClipboardWatcher =
        [&headlessStartCalls](winclipboardx::ClipboardWatcher& watcher,
                              winclipboardx::ClipboardWatcher::Callback onClipboardChanged) {
            ++headlessStartCalls;
            watcher.Start(std::move(onClipboardChanged));
        };

    winclipboardx::RuntimeServices services(hooks);
    FakeClipboardListenerRegistration registration;
    registration.allowRegister = false;

    const auto messageWindow = reinterpret_cast<HWND>(0x5454);

    services.Clipboard().SetMessageWindowHooks(registration.MakeHooks());

    winclipboardx::RuntimeServicesOptions options;
    options.databasePath = L"ignored.db";
    options.clipboardMessageWindow = messageWindow;
    options.onClipboardChanged = [] {};

    CHECK(services.Start(options) == false);
    CHECK(headlessStartCalls == 0);
    CHECK(registration.registeredWindows == std::vector<HWND>{messageWindow});
    CHECK(registration.unregisteredWindows.empty());
    CHECK(services.IsStarted() == false);
    CHECK(services.Storage().Snapshot().running == false);
    CHECK(services.Thumbnails().IsRunning() == false);
    CHECK(services.Clipboard().IsRunning() == false);
}

TEST_CASE("runtime services accept a message-window-oriented clipboard watcher start strategy") {
    winclipboardx::RuntimeServicesHooks hooks;
    hooks.openDatabase = [](const std::wstring&) {
        return winclipboardx::Database::OpenInMemory();
    };

    winclipboardx::RuntimeServices services(hooks);
    FakeClipboardListenerRegistration registration;
    int notifications = 0;
    std::vector<HWND> requestedWindows;
    std::vector<UINT> requestedMessages;

    const auto requestedWindow = reinterpret_cast<HWND>(0x6060);
    const auto strategyWindow = reinterpret_cast<HWND>(0x7070);
    const auto requestedMessage = WM_APP + 7;
    const auto strategyMessage = WM_APP + 11;

    services.Clipboard().SetMessageWindowHooks(registration.MakeHooks());

    winclipboardx::RuntimeServicesOptions options;
    options.databasePath = L"ignored.db";
    options.clipboardMessageWindow = requestedWindow;
    options.clipboardUpdateMessage = requestedMessage;
    options.onClipboardChanged = [&] { ++notifications; };
    options.startClipboardWatcherStrategy =
        [&](winclipboardx::ClipboardWatcher& watcher, winclipboardx::ClipboardWatcherStartRequest request) {
            requestedWindows.push_back(request.messageWindow);
            requestedMessages.push_back(request.updateMessage);
            return watcher.StartMessageWindow(strategyWindow, std::move(request.onClipboardChanged), strategyMessage);
        };

    REQUIRE(services.Start(options) == true);
    CHECK(requestedWindows == std::vector<HWND>{requestedWindow});
    CHECK(requestedMessages == std::vector<UINT>{requestedMessage});
    CHECK(registration.registeredWindows == std::vector<HWND>{strategyWindow});
    CHECK(services.Clipboard().UsesMessageWindow() == true);
    CHECK(services.Clipboard().MessageWindow() == strategyWindow);
    CHECK(services.Clipboard().ClipboardUpdateMessage() == strategyMessage);

    CHECK(services.Clipboard().RouteWindowMessage(strategyWindow, strategyMessage) == true);
    CHECK(notifications == 1);

    services.Stop();

    CHECK(registration.unregisteredWindows == std::vector<HWND>{strategyWindow});
}

TEST_CASE("runtime services route message-window clipboard notifications into history when text capture is configured") {
    winclipboardx::RuntimeServicesHooks hooks;
    hooks.openDatabase = [](const std::wstring&) {
        return winclipboardx::Database::OpenInMemory();
    };

    winclipboardx::RuntimeServices services(hooks);
    FakeClipboardListenerRegistration registration;
    int notifications = 0;
    std::vector<std::optional<std::wstring>> providedTexts{std::optional<std::wstring>(L"From window")};
    std::vector<long long> timestamps{100};
    std::size_t textIndex = 0;
    std::size_t timestampIndex = 0;

    const auto messageWindow = reinterpret_cast<HWND>(0x8080);

    services.Clipboard().SetMessageWindowHooks(registration.MakeHooks());

    winclipboardx::RuntimeServicesOptions options;
    options.databasePath = L"ignored.db";
    options.clipboardMessageWindow = messageWindow;
    options.onClipboardChanged = [&] { ++notifications; };
    options.clipboardCapture.readText = [&]() { return providedTexts.at(textIndex++); };
    options.clipboardCapture.now = [&]() { return timestamps.at(timestampIndex++); };

    REQUIRE(services.Start(options) == true);
    CHECK(services.Clipboard().RouteWindowMessage(messageWindow, WM_CLIPBOARDUPDATE) == true);
    CHECK(notifications == 0);

    services.Storage().WaitForIdle();
    CHECK(services.RouteClipboardWindowMessage(messageWindow, services.ClipboardCaptureCompletedMessage()) == true);
    CHECK(notifications == 1);

    winclipboardx::HistoryRepository history(*services.DatabaseHandle());
    const auto page = history.ListPage(0, 10, L"");
    REQUIRE(page.size() == 1);
    CHECK(page[0].textContent == L"From window");
    CHECK(page[0].dedupKey == winclipboardx::ContentFingerprint::ForText(page[0].textContent));

    services.Stop();

    CHECK(registration.unregisteredWindows == std::vector<HWND>{messageWindow});
}

TEST_CASE("runtime services return from WM_CLIPBOARDUPDATE routing before message-window capture finishes") {
    winclipboardx::RuntimeServicesHooks hooks;
    hooks.openDatabase = [](const std::wstring&) {
        return winclipboardx::Database::OpenInMemory();
    };

    winclipboardx::RuntimeServices services(hooks);
    FakeClipboardListenerRegistration registration;
    int notifications = 0;
    bool captureStarted = false;
    bool allowCaptureToFinish = false;
    std::mutex gateMutex;
    std::condition_variable captureStartedSignal;
    std::condition_variable releaseCaptureSignal;

    const auto messageWindow = reinterpret_cast<HWND>(0x8081);

    services.Clipboard().SetMessageWindowHooks(registration.MakeHooks());

    winclipboardx::RuntimeServicesOptions options;
    options.databasePath = L"ignored.db";
    options.clipboardMessageWindow = messageWindow;
    options.onClipboardChanged = [&] { ++notifications; };
    options.clipboardCapture.readText = [&]() -> std::optional<std::wstring> {
        {
            std::lock_guard<std::mutex> lock(gateMutex);
            captureStarted = true;
        }
        captureStartedSignal.notify_one();

        std::unique_lock<std::mutex> lock(gateMutex);
        releaseCaptureSignal.wait(lock, [&] { return allowCaptureToFinish; });
        return L"Queued capture";
    };
    options.clipboardCapture.now = []() { return 222LL; };

    REQUIRE(services.Start(options) == true);

    auto routeFuture = std::async(std::launch::async, [&] {
        return services.RouteClipboardWindowMessage(messageWindow, WM_CLIPBOARDUPDATE);
    });

    REQUIRE(routeFuture.wait_for(250ms) == std::future_status::ready);
    {
        std::unique_lock<std::mutex> lock(gateMutex);
        REQUIRE(captureStartedSignal.wait_for(lock, 1s, [&] { return captureStarted; }));
    }

    CHECK(notifications == 0);
    CHECK(services.Storage().Snapshot().running == true);

    winclipboardx::HistoryRepository history(*services.DatabaseHandle());
    CHECK(history.ListPage(0, 10, L"").empty());

    {
        std::lock_guard<std::mutex> lock(gateMutex);
        allowCaptureToFinish = true;
    }
    releaseCaptureSignal.notify_one();

    CHECK(routeFuture.get() == true);

    services.Storage().WaitForIdle();
    const auto page = history.ListPage(0, 10, L"");
    REQUIRE(page.size() == 1);
    CHECK(page[0].textContent == L"Queued capture");
    CHECK(notifications == 0);

    CHECK(services.RouteClipboardWindowMessage(messageWindow, services.ClipboardCaptureCompletedMessage()) == true);
    CHECK(notifications == 1);

    services.Stop();
}

TEST_CASE("runtime bootstrap routes configured clipboard update messages through application into runtime services") {
    std::vector<std::optional<std::wstring>> providedTexts{
        std::optional<std::wstring>(L"beta"),
    };
    std::vector<long long> timestamps{200};
    std::size_t textIndex = 0;
    std::size_t timestampIndex = 0;
    const auto hwnd = reinterpret_cast<HWND>(0x8181);
    const auto configuredMessage = WM_APP + 41;
    winclipboardx::RuntimeServices* runtimeServices = nullptr;

    winclipboardx::RuntimeServicesHooks runtimeServicesHooks;
    runtimeServicesHooks.openDatabase = [](const std::wstring&) {
        auto database = winclipboardx::Database::OpenInMemory();
        winclipboardx::HistoryRepository history(*database);
        history.InsertText(L"alpha", L"alpha", false, 100);
        return database;
    };

    winclipboardx::RuntimeBootstrapHooks hooks;
    hooks.singleInstance.acquire = [] { return true; };
    hooks.dataDirectory = [] {
        return (std::filesystem::temp_directory_path() / L"messages").wstring();
    };
    hooks.createRuntimeServices = [&runtimeServicesHooks, &runtimeServices]() {
        auto services = std::make_unique<winclipboardx::RuntimeServices>(runtimeServicesHooks);
        runtimeServices = services.get();
        return services;
    };
    hooks.startRuntimeServices = [&providedTexts, &timestamps, &textIndex, &timestampIndex, configuredMessage](
                                     winclipboardx::RuntimeServices& services,
                                     const winclipboardx::RuntimeBootstrapPlan&,
                                     HWND ownerWindow) {
        winclipboardx::RuntimeServicesOptions options;
        options.databasePath = L"ignored.db";
        options.clipboardMessageWindow = ownerWindow;
        options.clipboardUpdateMessage = configuredMessage;
        options.clipboardCapture.readText = [&]() { return providedTexts.at(textIndex++); };
        options.clipboardCapture.now = [&]() { return timestamps.at(timestampIndex++); };
        return services.Start(options);
    };
    hooks.createApplication = [hwnd](HINSTANCE, const winclipboardx::RuntimeBootstrapPlan& plan) {
        return std::make_unique<winclipboardx::Application>(nullptr, plan.settings, HeadlessApplicationHooks(hwnd));
    };
    hooks.runApplication = [&runtimeServices, hwnd, configuredMessage](winclipboardx::Application& application) {
        REQUIRE(runtimeServices != nullptr);
        CHECK(runtimeServices->Clipboard().IsRunning() == true);
        CHECK(runtimeServices->Clipboard().UsesMessageWindow() == true);
        CHECK(runtimeServices->Clipboard().MessageWindow() == hwnd);
        CHECK(runtimeServices->Clipboard().ClipboardUpdateMessage() == configuredMessage);
        CHECK(application.WindowRowCount() == 1);
        CHECK(application.ProcessWindowMessage(WM_CLIPBOARDUPDATE, 0, 0) == false);
        CHECK(application.WindowRowCount() == 1);

        CHECK(application.ProcessWindowMessage(configuredMessage, 0, 0) == true);
        CHECK(application.WindowRowCount() == 1);
        runtimeServices->Storage().WaitForIdle();
        CHECK(application.ProcessWindowMessage(runtimeServices->ClipboardCaptureCompletedMessage(), 0, 0) == true);
        CHECK(application.WindowRowCount() == 2);
        return true;
    };

    CHECK(winclipboardx::RuntimeBootstrap(hooks).Run(nullptr) == 0);
}
