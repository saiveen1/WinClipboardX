#include "app/Application.h"

#include <chrono>
#include <cwctype>
#include <filesystem>
#include <utility>
#include <vector>

#include <commctrl.h>

#include "app/AppPaths.h"
#include "app/DataDirectoryMigration.h"
#include "app/DataRootLocator.h"
#include "app/RuntimeBootstrap.h"
#include "platform/WinVPolicy.h"
#include "ui/UiLanguage.h"

namespace winclipboardx {
namespace {

long long CurrentUnixTimestampMillis() {
    const auto now = std::chrono::system_clock::now().time_since_epoch();
    return std::chrono::duration_cast<std::chrono::milliseconds>(now).count();
}

UINT ClipboardCaptureCompletedMessageId() {
    static const UINT message = ::RegisterWindowMessageW(L"WinClipboardX.RuntimeServices.ClipboardCaptureCompleted");
    return message;
}

bool CanUseRealWinVPolicy(const HINSTANCE instance) {
    return instance != nullptr;
}

std::wstring ResolveInitialSettingsPath() {
    const auto activeRoot = DataRootLocator::ResolveActiveDataDirectory(
        AppPaths::BootstrapPath(),
        AppPaths::DefaultDataDirectory());
    return AppPaths::SettingsPathForTest(activeRoot);
}

std::wstring ResolveConfiguredImageStoreRoot(const std::wstring& settingsPath) {
    if (!settingsPath.empty()) {
        const std::filesystem::path path(settingsPath);
        if (path.has_parent_path()) {
            return path.parent_path().wstring();
        }
    }

    return DataRootLocator::ResolveActiveDataDirectory(
        AppPaths::BootstrapPath(),
        AppPaths::DefaultDataDirectory());
}

std::wstring Trimmed(const std::wstring& value) {
    std::size_t start = 0;
    while (start < value.size() && std::iswspace(value[start]) != 0) {
        ++start;
    }

    std::size_t end = value.size();
    while (end > start && std::iswspace(value[end - 1]) != 0) {
        --end;
    }

    return value.substr(start, end - start);
}

bool ConfirmWinVTakeoverWithSystemDialog(const HWND ownerWindow) {
    return ::MessageBoxW(
               ownerWindow,
               UiText(L"WinClipboardX needs to disable the system Win+V clipboard history shortcut and restart Explorer to take over Win+V. Continue?",
                      L"接管 Win+V 需要禁用系统剪贴板历史快捷键并重启资源管理器。是否继续？"),
               UiText(L"Take Over Win+V", L"接管 Win+V"),
               MB_ICONQUESTION | MB_YESNO | MB_DEFBUTTON2) == IDYES;
}

LRESULT CALLBACK ApplicationWindowSubclassProc(
    HWND hwnd,
    UINT message,
    WPARAM wParam,
    LPARAM lParam,
    UINT_PTR,
    DWORD_PTR refData) {
    auto* application = reinterpret_cast<Application*>(refData);
    if (application != nullptr &&
        application->ShouldHandleWindowMessage(message) &&
        application->ProcessWindowMessage(message, wParam, lParam)) {
        return 0;
    }

    return DefSubclassProc(hwnd, message, wParam, lParam);
}

}  // namespace

Application::Application(HINSTANCE instance, Settings settings, ApplicationHooks hooks)
    : instance_(instance),
      settings_(std::move(settings)),
      hooks_(std::move(hooks)),
      mainWindow_(hooks_.mainWindowCallbacks, hooks_.mainWindowPlatformHooks),
      previewWindow_(hooks_.previewWindowCallbacks),
      settingsPath_(ResolveInitialSettingsPath()) {
    auto trayCallbacks = hooks_.trayIconCallbacks;
    const auto userOnCommand = trayCallbacks.onCommand;
    trayCallbacks.onCommand = [this, userOnCommand](TrayCommand command) {
        if (userOnCommand) {
            userOnCommand(command);
        }

        HandleTrayCommand(command);
    };
    trayIcon_ = TrayIcon(std::move(trayCallbacks));
    hotkeys_ = HotkeyManager(hooks_.hotkeyManagerCallbacks);
}

Application::~Application() {
    *maintenanceCanceled_ = true;
    maintenanceWorker_.Stop();
}

std::function<bool()> Application::MaintenanceCancellationCheck() const {
    return [flag = maintenanceCanceled_] { return flag->load(); };
}

void Application::SetRuntimeSettingsHandler(std::function<void(const Settings&)> handler) {
    runtimeSettingsHandler_ = std::move(handler);
}

void Application::EnableBackgroundMaintenance() {
    *maintenanceCanceled_ = false;
    backgroundMaintenance_ = true;
    maintenanceWorker_.Start();
}

Application::MaintenanceTask Application::BuildMaintenanceTask(const SettingsDialogState& state) const {
    return [state, exportHandler = databaseExportHandler_, clearHandler = historyClearHandler_,
            cleanupHandler = imageCleanupHandler_] {
        MaintenanceOutcome outcome;
        if (state.requestDatabaseExport) {
            outcome.messages.push_back(exportHandler ? exportHandler(state.exportDirectoryPath).message
                : UiText(L"Database export is unavailable in this session.", L"当前会话无法导出数据库。"));
        }
        if (state.historyClearScope != HistoryClearScope::None) {
            if (clearHandler) {
                const auto result = clearHandler(state.historyClearScope);
                outcome.refresh = result.success;
                outcome.messages.push_back(result.message);
            } else outcome.messages.push_back(UiText(L"History cleanup is unavailable in this session.", L"当前会话无法清理历史记录。"));
        }
        if (state.requestImageCleanup) {
            if (cleanupHandler) {
                const auto result = cleanupHandler();
                outcome.refresh = outcome.refresh || result.success;
                outcome.messages.push_back(result.message);
            } else outcome.messages.push_back(UiText(L"Image cleanup is unavailable in this session.", L"当前会话无法清理图片。"));
        }
        return outcome;
    };
}

void Application::QueueMaintenance(MaintenanceTask task) {
    if (maintenanceBusy_) {
        ShowMessage(UiText(L"A clipboard data operation is still running. Please wait for it to finish.", L"剪贴板数据操作仍在进行，请等待完成。"), L"WinClipboardX");
        return;
    }
    maintenanceBusy_ = true;
    mainWindow_.SetDataActionsEnabled(false);
    mainWindow_.SetActivityText(UiText(L"Working on clipboard data...", L"正在处理剪贴板数据…"));
    const auto window = MainWindowHandle();
    maintenanceWorker_.Post([this, task = std::move(task), window] {
        MaintenanceOutcome outcome;
        try { outcome = task(); }
        catch (...) { outcome.messages.push_back(UiText(L"The data operation failed. Please try again.", L"数据操作失败，请重试。")); }
        {
            std::lock_guard<std::mutex> lock(maintenanceMutex_);
            maintenanceOutcome_ = std::move(outcome);
        }
        ::PostMessageW(window, kMaintenanceReadyMessage, 0, 0);
    });
}

void Application::CompleteMaintenance(MaintenanceOutcome outcome) {
    if (outcome.refresh && mainWindow_.ContentModel()) mainWindow_.ContentModel()->MarkDirty();
    std::wstring message;
    for (const auto& part : outcome.messages) {
        if (part.empty()) continue;
        if (!message.empty()) message += L"\n\n";
        message += part;
    }
    if (!message.empty()) ShowMessage(message, UiText(L"WinClipboardX Data Maintenance", L"WinClipboardX 数据维护"));
}

int Application::RunEntryPoint(HINSTANCE instance) {
    return RunEntryPoint(instance, RuntimeBootstrapHooks{});
}

int Application::RunEntryPoint(HINSTANCE instance, const RuntimeBootstrapHooks& runtimeHooks) {
    return RuntimeBootstrap(runtimeHooks).Run(instance);
}

bool Application::Initialize() {
    if (initialized_) {
        return true;
    }

    exitRequested_ = false;
    SetUiLanguage(settings_.uiLanguage);
    const auto imageStoreRoot = ResolveConfiguredImageStoreRoot(settingsPath_);
    mainWindow_.SetImageStoreRoot(imageStoreRoot);
    previewWindow_.SetImageStoreRoot(imageStoreRoot);
    mainWindow_.SetAutoFocusSearch(settings_.autoFocusSearch);
    mainWindow_.SetHideAfterPaste(settings_.hideAfterPaste);
    mainWindow_.SetPasteToTop(settings_.pasteToTop);
    mainWindow_.SetListPresentation(settings_.compactListLayout, settings_.showListDetails);
    mainWindow_.SetWindowMetrics(settings_.windowWidth, settings_.windowHeight, settings_.windowAnchorMode);

    if (!AcquireSingleInstance()) {
        return false;
    }

    if (!CreateMainWindow()) {
        return false;
    }

    if (!EnsureWinVPolicyReady()) {
        return false;
    }

    if (previewWindow_.Create(instance_)) {
        mainWindow_.AttachPreviewWindow(&previewWindow_);
    }
    mainWindow_.SetImagePreviewEnabled(settings_.enableImagePreview);
    mainWindow_.SetAutoHideOnFocusLoss(settings_.autoHideOnFocusLoss);

    const auto ownerWindow = MainWindowHandle();
    if (!InstallWindowMessageBridge(ownerWindow)) {
        return false;
    }
    if (!CreateTrayIcon(ownerWindow)) {
        return false;
    }

    if (!RegisterToggleHotkey(ownerWindow)) {
        return false;
    }

    initialized_ = true;
    return true;
}

bool Application::Run() {
    if (running_) {
        return false;
    }

    if (!Initialize()) {
        return false;
    }

    running_ = true;
    const auto runLoopSucceeded = ExecuteRunLoop();
    running_ = false;
    Shutdown();
    return runLoopSucceeded;
}

void Application::Shutdown() {
    *maintenanceCanceled_ = true;
    maintenanceWorker_.Stop();
    maintenanceBusy_ = false;
    if (!initialized_) {
        return;
    }

    mainWindow_.RouteCommand(MainWindowCommand::Hide);

    const auto ownerWindow = MainWindowHandle();
    hotkeys_.Unregister(ownerWindow, kToggleHotkeyId);
    ::KillTimer(ownerWindow, kTrayRecoveryTimerId);
    trayIcon_.Destroy();
    RemoveWindowMessageBridge(ownerWindow);
    if (!Settings::IsWinVHotkey(settings_.toggleHotkey)) {
        (void)RestoreWinVPolicyIfOwned();
    }

    if (hooks_.onShutdown) {
        hooks_.onShutdown(*this);
    }

    initialized_ = false;
}

void Application::AttachContentModel(MainWindowContentModel* contentModel) {
    mainWindow_.AttachContentModel(contentModel);
}

void Application::SetRuntimeMessageRouter(RuntimeMessageRouter router) {
    runtimeMessageRouter_ = std::move(router);
}

void Application::SetSettingsPath(std::wstring settingsPath) {
    settingsPath_ = std::move(settingsPath);
    const auto imageStoreRoot = ResolveConfiguredImageStoreRoot(settingsPath_);
    mainWindow_.SetImageStoreRoot(imageStoreRoot);
    previewWindow_.SetImageStoreRoot(imageStoreRoot);
}

void Application::SetDataMaintenanceHandlers(
    DatabaseExportHandler exportHandler,
    HistoryClearHandler clearHandler,
    ImageCleanupHandler cleanupHandler) {
    databaseExportHandler_ = std::move(exportHandler);
    historyClearHandler_ = std::move(clearHandler);
    imageCleanupHandler_ = std::move(cleanupHandler);
}

HWND Application::WindowHandle() const noexcept {
    return MainWindowHandle();
}

int Application::WindowRowCount() const noexcept {
    return mainWindow_.ListAdapter().RowCount();
}

bool Application::HasWindowContentModel() const noexcept {
    return mainWindow_.ContentModel() != nullptr;
}

const std::optional<DataRootMigrationRequest>& Application::PendingDataRootMigration() const noexcept {
    return pendingDataRootMigration_;
}

std::optional<DataRootMigrationRequest> Application::TakePendingDataRootMigration() {
    auto request = pendingDataRootMigration_;
    pendingDataRootMigration_.reset();
    return request;
}

bool Application::ProcessWindowMessage(UINT message, WPARAM wParam, LPARAM lParam) {
    if (!initialized_) {
        return false;
    }

    if (TrayIcon::TaskbarCreatedMessage() != 0 && message == TrayIcon::TaskbarCreatedMessage()) {
        trayRecoveryAttempts_ = 0;
        RestoreTrayIcon();
        return true;
    }
    if (message == WM_TIMER && wParam == kTrayRecoveryTimerId) {
        RestoreTrayIcon();
        return true;
    }

    if (message == kMaintenanceReadyMessage) {
        std::optional<MaintenanceOutcome> outcome;
        {
            std::lock_guard<std::mutex> lock(maintenanceMutex_);
            outcome.swap(maintenanceOutcome_);
        }
        if (outcome) {
            maintenanceBusy_ = false;
            mainWindow_.SetDataActionsEnabled(true);
            mainWindow_.SetActivityText(L"");
            CompleteMaintenance(std::move(*outcome));
            if (migrateAfterMaintenance_) {
                auto target = std::move(*migrateAfterMaintenance_);
                migrateAfterMaintenance_.reset();
                RequestExitForDataRootMigration(std::move(target));
            }
        }
        return true;
    }

    if (message == WM_HOTKEY) {
        return HandleHotkey(static_cast<int>(wParam));
    }

    if (message == WM_KEYDOWN) {
        const auto now = CurrentUnixTimestampMillis();
        return mainWindow_.RouteKeyDown(
            static_cast<UINT>(wParam),
            MainWindowKeyModifiers{IsShiftPressed(), IsControlPressed()},
            now);
    }

    if (message == WM_CHAR) {
        return mainWindow_.RouteCharacterInput(static_cast<wchar_t>(wParam));
    }

    if (message == WM_COMMAND) {
        const auto control = reinterpret_cast<HWND>(lParam);
        if (control != nullptr) {
            const auto now = CurrentUnixTimestampMillis();
            return mainWindow_.RouteControlNotification(
                control,
                static_cast<UINT>(HIWORD(static_cast<DWORD_PTR>(wParam))),
                now,
                lParam);
        }

        return trayIcon_.DispatchCommand(static_cast<UINT>(LOWORD(static_cast<DWORD_PTR>(wParam))));
    }

    if (message == WM_NOTIFY) {
        const auto* notification = reinterpret_cast<const NMHDR*>(lParam);
        if (notification != nullptr && notification->hwndFrom != nullptr) {
            const auto now = CurrentUnixTimestampMillis();
            return mainWindow_.RouteControlNotification(
                notification->hwndFrom,
                static_cast<UINT>(notification->code),
                now,
                lParam);
        }
    }

    if (runtimeMessageRouter_) {
        if (runtimeMessageRouter_(MainWindowHandle(), message, wParam, lParam)) {
            return true;
        }
    }

    return trayIcon_.HandleCallbackMessage(message, lParam);
}

bool Application::HandleTrayCommand(TrayCommand command) {
    if (!initialized_) {
        return false;
    }

    switch (command) {
        case TrayCommand::TogglePopup:
            return mainWindow_.RouteCommand(MainWindowCommand::ToggleVisibility);
        case TrayCommand::ShowHistory:
            return mainWindow_.RouteCommand(MainWindowCommand::ShowHistory);
        case TrayCommand::ShowFavorites:
            return mainWindow_.RouteCommand(MainWindowCommand::ShowFavorites);
        case TrayCommand::OpenSettings:
            return OpenSettingsDialog();
        case TrayCommand::ExitApplication:
            exitRequested_ = true;
            if (hooks_.requestExit) {
                hooks_.requestExit();
            } else {
                PostQuitMessage(0);
            }

            return true;
        default:
            return false;
    }
}

bool Application::HandleHotkey(int hotkeyId) {
    if (!initialized_ || hotkeyId != kToggleHotkeyId) {
        return false;
    }

    return mainWindow_.RouteCommand(MainWindowCommand::ToggleVisibility);
}

bool Application::ExitRequested() const noexcept {
    return exitRequested_;
}

bool Application::ExecuteRunLoop() {
    if (hooks_.runLoop) {
        return hooks_.runLoop(*this);
    }

    MSG message{};
    while (!exitRequested_) {
        const auto messageResult = GetMessageW(&message, nullptr, 0, 0);
        if (messageResult == -1) {
            return false;
        }

        if (messageResult == 0) {
            break;
        }

        TranslateMessage(&message);

        if (ProcessWindowMessage(message.message, message.wParam, message.lParam)) {
            continue;
        }

        DispatchMessageW(&message);
    }

    return true;
}

bool Application::AcquireSingleInstance() {
    if (bootstrapInstance_ != nullptr) {
        return bootstrapInstance_->IsHeld();
    }
    if (hooks_.acquireSingleInstance) {
        return hooks_.acquireSingleInstance();
    }

    return singleInstance_.Acquire();
}

bool Application::CreateMainWindow() {
    if (hooks_.createMainWindow) {
        return hooks_.createMainWindow(instance_);
    }

    return mainWindow_.Create(instance_);
}

HWND Application::MainWindowHandle() const {
    if (hooks_.mainWindowHandle) {
        return hooks_.mainWindowHandle();
    }

    return mainWindow_.Handle();
}

bool Application::CreateTrayIcon(HWND ownerWindow) {
    if (hooks_.createTrayIcon) {
        if (!hooks_.createTrayIcon(ownerWindow)) {
            return false;
        }

        if (!trayIcon_.IsCreated()) {
            return trayIcon_.Create(ownerWindow);
        }

        return true;
    }

    return trayIcon_.Create(ownerWindow);
}

bool Application::RegisterToggleHotkey(HWND ownerWindow) {
    if (hooks_.registerToggleHotkey) {
        return hooks_.registerToggleHotkey(ownerWindow, kToggleHotkeyId, settings_.toggleHotkey);
    }

    return hotkeys_.RegisterToggleHotkey(ownerWindow, kToggleHotkeyId, settings_.toggleHotkey);
}

void Application::RestoreTrayIcon() {
    const auto window = MainWindowHandle();
    if (trayRecoveryAttempts_ >= 5) return;
    if (trayIcon_.Restore()) {
        ::KillTimer(window, kTrayRecoveryTimerId);
        trayRecoveryAttempts_ = 0;
    } else if (++trayRecoveryAttempts_ < 5 && ::IsWindow(window)) {
        ::SetTimer(window, kTrayRecoveryTimerId, 1000, nullptr);
    } else {
        ::KillTimer(window, kTrayRecoveryTimerId);
        ::OutputDebugStringW(L"WinClipboardX: unable to restore the tray icon.\n");
    }
}

bool Application::OpenSettingsDialog() {
    if (maintenanceBusy_) {
        ShowMessage(UiText(L"A clipboard data operation is still running. Please wait for it to finish.", L"剪贴板数据操作仍在进行，请等待完成。"), L"WinClipboardX");
        return true;
    }
    SettingsDialog dialog(hooks_.settingsDialogShowHandler, hooks_.settingsDialogPlatformHooks);
    auto updatedSettings = settings_;
    const auto currentDataRoot = CurrentDataRoot();
    if (!dialog.ShowModal(MainWindowHandle(), currentDataRoot, updatedSettings)) {
        return true;
    }

    const auto requestedDataRootText = Trimmed(dialog.LastAcceptedState().dataRootPath);
    const std::filesystem::path current(currentDataRoot);
    const std::filesystem::path requested(requestedDataRootText.empty() ? currentDataRoot : requestedDataRootText);
    if (!current.is_absolute() || !requested.is_absolute()) {
        ShowMessage(UiText(L"The data directory must be an absolute path. Your previous settings are unchanged.",
                           L"数据目录必须为绝对路径。已保留原设置。"), L"WinClipboardX");
        return true;
    }
    const auto requestedDataRoot = requested.lexically_normal().wstring();
    const auto dataRootChanged = current.lexically_normal().wstring() != requestedDataRoot;
    if (dataRootChanged) {
        const auto migrationValidation = DataDirectoryMigration::ValidateMove(currentDataRoot, requestedDataRoot);
        if (!migrationValidation.success) {
            ::MessageBoxW(
                MainWindowHandle(),
                migrationValidation.message.c_str(),
                UiText(L"WinClipboardX Data Directory", L"WinClipboardX 数据目录"),
                MB_OK | MB_ICONWARNING);
            return true;
        }
    }
    const auto previousSettings = settings_;
    const auto hotkeyChanged = updatedSettings.toggleHotkey != settings_.toggleHotkey;
    const auto previousUsedWinV = Settings::IsWinVHotkey(settings_.toggleHotkey);
    const auto updatedUsesWinV = Settings::IsWinVHotkey(updatedSettings.toggleHotkey);

    if (hotkeyChanged && !HotkeyManager::ParseHotkeyForTest(
            MainWindowHandle(), kToggleHotkeyId, updatedSettings.toggleHotkey)) {
        ShowMessage(UiText(L"The hotkey is invalid. Your previous settings are unchanged.", L"快捷键无效，已保留原设置。"), UiText(L"WinClipboardX Hotkey", L"WinClipboardX 快捷键"));
        return true;
    }

    if (updatedUsesWinV && !previousUsedWinV) {
        settings_ = updatedSettings;
        if (!EnsureWinVPolicyReady()) {
            settings_ = previousSettings;
            (void)settings_.SaveToFile(settingsPath_);
            return true;
        }
        updatedSettings = settings_;
    }

    settings_ = std::move(updatedSettings);
    if (hotkeyChanged) {
        const auto ownerWindow = MainWindowHandle();
        hotkeys_.Unregister(ownerWindow, kToggleHotkeyId);
        const auto registered = RegisterToggleHotkey(ownerWindow);
        const auto policyReady = registered &&
            (updatedUsesWinV || !previousUsedWinV || RestoreWinVPolicyIfOwned());
        if (!policyReady) {
            hotkeys_.Unregister(ownerWindow, kToggleHotkeyId);
            auto restoredPolicy = true;
            if (!previousSettings.systemWinVDisabledByApp && settings_.systemWinVDisabledByApp) {
                restoredPolicy = RestoreWinVPolicyIfOwned();
            }
            settings_ = previousSettings;
            // Retain ownership if rollback failed so a later attempt can restore it.
            if (!restoredPolicy) settings_.systemWinVDisabledByApp = true;
            const auto restoredHotkey = RegisterToggleHotkey(ownerWindow);
            const auto saved = settings_.SaveToFile(settingsPath_);
            std::wstring message = registered
                ? UiText(L"The system Win+V setting could not be restored. The hotkey change was cancelled.", L"无法恢复系统 Win+V 设置，已取消快捷键更改。")
                : UiText(L"The new hotkey could not be registered. It may be in use by another application.", L"无法注册新快捷键，可能已被其他应用占用。");
            if (restoredHotkey) message += UiText(L"\nYour previous hotkey is restored.", L"\n已恢复原快捷键。");
            else message += UiText(L"\nThe previous hotkey could not be restored. Open Settings from the tray to choose another.", L"\n无法恢复原快捷键，请从托盘打开设置并选择其他快捷键。");
            if (!restoredPolicy) message += UiText(L"\nThe system Win+V setting still needs restoration.", L"\n仍需恢复系统 Win+V 设置。");
            if (!saved) message += UiText(L"\nThe previous settings could not be saved to disk.", L"\n无法将原设置保存到磁盘。");
            ShowMessage(message, UiText(L"WinClipboardX Hotkey", L"WinClipboardX 快捷键"));
            return true;
        }
    }

    mainWindow_.SetAutoFocusSearch(settings_.autoFocusSearch);
    mainWindow_.SetHideAfterPaste(settings_.hideAfterPaste);
    mainWindow_.SetPasteToTop(settings_.pasteToTop);
    mainWindow_.SetListPresentation(settings_.compactListLayout, settings_.showListDetails);
    mainWindow_.SetWindowMetrics(settings_.windowWidth, settings_.windowHeight, settings_.windowAnchorMode);
    mainWindow_.SetImagePreviewEnabled(settings_.enableImagePreview);
    mainWindow_.SetAutoHideOnFocusLoss(settings_.autoHideOnFocusLoss);

    SetUiLanguage(settings_.uiLanguage);
    mainWindow_.RefreshLanguage();
    if (runtimeSettingsHandler_) runtimeSettingsHandler_(settings_);
    if (!settings_.SaveToFile(settingsPath_)) {
        ShowMessage(
            UiText(L"Settings were applied for this session but could not be saved. Check the data directory permissions and try again. Data maintenance and migration were not started.",
                   L"设置已应用于当前会话，但无法保存。请检查数据目录的写入权限后重试。数据维护和迁移尚未开始。"),
            UiText(L"WinClipboardX Settings", L"WinClipboardX 设置"));
        return true;
    }
    if (dialog.HasAcceptedState()) {
        const auto& state = dialog.LastAcceptedState();
        if (state.requestDatabaseExport || state.historyClearScope != HistoryClearScope::None ||
            state.requestImageCleanup) {
            auto task = BuildMaintenanceTask(state);
            if (backgroundMaintenance_) QueueMaintenance(std::move(task));
            else CompleteMaintenance(task());
        }
    }

    if (dataRootChanged) {
        if (backgroundMaintenance_ && maintenanceBusy_) {
            migrateAfterMaintenance_ = requestedDataRoot;
            return true;
        }
        RequestExitForDataRootMigration(requestedDataRoot);
        return true;
    }

    return true;
}

bool Application::ShouldHandleWindowMessage(UINT message) const noexcept {
    if ((TrayIcon::TaskbarCreatedMessage() != 0 && message == TrayIcon::TaskbarCreatedMessage()) || message == WM_TIMER)
        return true;
    if (message == kMaintenanceReadyMessage) return true;
    if (message == WM_HOTKEY || message == WM_KEYDOWN || message == WM_CHAR || message == WM_COMMAND || message == WM_NOTIFY ||
        message == WM_CLIPBOARDUPDATE || message == ClipboardCaptureCompletedMessageId()) {
        return true;
    }

    if (message == trayIcon_.CallbackMessage()) {
        return true;
    }

    return false;
}

bool Application::InstallWindowMessageBridge(HWND ownerWindow) {
    if (windowMessageBridgeInstalled_) {
        return true;
    }

    if (ownerWindow == nullptr || ::IsWindow(ownerWindow) == FALSE) {
        return true;
    }

    if (!::SetWindowSubclass(ownerWindow, ApplicationWindowSubclassProc, 1, reinterpret_cast<DWORD_PTR>(this))) {
        return false;
    }

    windowMessageBridgeInstalled_ = true;
    return true;
}

void Application::RemoveWindowMessageBridge(HWND ownerWindow) {
    if (!windowMessageBridgeInstalled_) {
        return;
    }

    if (ownerWindow != nullptr && ::IsWindow(ownerWindow) != FALSE) {
        ::RemoveWindowSubclass(ownerWindow, ApplicationWindowSubclassProc, 1);
    }

    windowMessageBridgeInstalled_ = false;
}

bool Application::IsShiftPressed() const {
    if (hooks_.isShiftPressed) {
        return hooks_.isShiftPressed();
    }

    return (GetKeyState(VK_SHIFT) & 0x8000) != 0;
}

bool Application::IsControlPressed() const {
    if (hooks_.isControlPressed) {
        return hooks_.isControlPressed();
    }

    return (GetKeyState(VK_CONTROL) & 0x8000) != 0;
}

bool Application::EnsureWinVPolicyReady() {
    if (!Settings::IsWinVHotkey(settings_.toggleHotkey)) {
        if (settings_.systemWinVDisabledByApp) {
            return RestoreWinVPolicyIfOwned();
        }
        return true;
    }

    if (!hooks_.confirmWinVTakeover && !hooks_.disableSystemWinV && !CanUseRealWinVPolicy(instance_)) {
        return true;
    }

    const auto systemDisabled = IsSystemWinVDisabled();
    if (systemDisabled) {
        return true;
    }

    if (settings_.systemWinVDisabledByApp) {
        if (DisableSystemWinV()) {
            (void)settings_.SaveToFile(settingsPath_);
            return true;
        }

        settings_.systemWinVDisabledByApp = false;
        (void)settings_.SaveToFile(settingsPath_);
        return false;
    }

    WinVTakeoverRequest request;
    request.hotkeyText = settings_.toggleHotkey;
    request.systemWinVDisabled = systemDisabled;
    request.systemWinVDisabledByApp = settings_.systemWinVDisabledByApp;

    bool confirmed = false;
    if (hooks_.confirmWinVTakeover) {
        confirmed = hooks_.confirmWinVTakeover(request);
    } else if (CanUseRealWinVPolicy(instance_)) {
        confirmed = ConfirmWinVTakeoverWithSystemDialog(MainWindowHandle());
    }

    if (!confirmed) {
        return false;
    }

    if (!DisableSystemWinV()) {
        return false;
    }

    settings_.systemWinVDisabledByApp = true;
    (void)settings_.SaveToFile(settingsPath_);
    return true;
}

bool Application::RestoreWinVPolicyIfOwned() {
    if (!settings_.systemWinVDisabledByApp) {
        return true;
    }

    if (!RestoreSystemWinV()) {
        return false;
    }

    settings_.systemWinVDisabledByApp = false;
    (void)settings_.SaveToFile(settingsPath_);
    return true;
}

void Application::ShowMessage(const std::wstring& message, const std::wstring& title) const {
    if (hooks_.showMessage) {
        hooks_.showMessage(message, title);
        return;
    }

    ::MessageBoxW(MainWindowHandle(), message.c_str(), title.c_str(), MB_OK | MB_ICONINFORMATION);
}

std::wstring Application::CurrentDataRoot() const {
    return ResolveConfiguredImageStoreRoot(settingsPath_);
}

void Application::RequestExitForDataRootMigration(std::wstring targetDataRoot) {
    pendingDataRootMigration_ = DataRootMigrationRequest{
        CurrentDataRoot(),
        std::move(targetDataRoot),
    };
    exitRequested_ = true;
    if (hooks_.requestExit) {
        hooks_.requestExit();
    } else {
        PostQuitMessage(0);
    }
}

bool Application::IsSystemWinVDisabled() const {
    if (hooks_.isSystemWinVDisabled) {
        return hooks_.isSystemWinVDisabled();
    }

    if (!CanUseRealWinVPolicy(instance_)) {
        return false;
    }

    return WinVPolicy::IsSystemWinVDisabled();
}

bool Application::DisableSystemWinV() {
    if (hooks_.disableSystemWinV) {
        return hooks_.disableSystemWinV();
    }

    if (!CanUseRealWinVPolicy(instance_)) {
        return true;
    }

    return WinVPolicy::DisableSystemWinVAndRestartExplorer();
}

bool Application::RestoreSystemWinV() {
    if (hooks_.restoreSystemWinV) {
        return hooks_.restoreSystemWinV();
    }

    if (!CanUseRealWinVPolicy(instance_)) {
        return true;
    }

    return WinVPolicy::RestoreSystemWinVAndRestartExplorer();
}

}  // namespace winclipboardx
