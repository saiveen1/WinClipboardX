#pragma once

#include <functional>
#include <optional>
#include <mutex>
#include <vector>
#include <atomic>
#include "storage/StorageWorker.h"

#include <windows.h>

#include "app/DataMaintenance.h"
#include "app/Settings.h"
#include "platform/HotkeyManager.h"
#include "platform/SingleInstance.h"
#include "platform/TrayIcon.h"
#include "ui/SettingsDialog.h"
#include "ui/MainWindowContentModel.h"
#include "ui/MainWindow.h"
#include "ui/PreviewWindow.h"

namespace winclipboardx {

class Application;
struct RuntimeBootstrapHooks;

struct WinVTakeoverRequest {
    std::wstring hotkeyText;
    bool systemWinVDisabled = false;
    bool systemWinVDisabledByApp = false;
};

struct DataRootMigrationRequest {
    std::wstring sourceDataRoot;
    std::wstring targetDataRoot;
};

struct ApplicationHooks {
    std::function<bool()> acquireSingleInstance;
    std::function<bool(HINSTANCE)> createMainWindow;
    std::function<HWND()> mainWindowHandle;
    std::function<bool(HWND)> createTrayIcon;
    std::function<bool(HWND, int, const std::wstring&)> registerToggleHotkey;
    std::function<bool()> isShiftPressed;
    std::function<bool()> isControlPressed;
    std::function<bool(Application&)> runLoop;
    MainWindowCallbacks mainWindowCallbacks;
    MainWindowPlatformHooks mainWindowPlatformHooks;
    PreviewWindowCallbacks previewWindowCallbacks;
    TrayIconCallbacks trayIconCallbacks;
    HotkeyManagerCallbacks hotkeyManagerCallbacks;
    SettingsDialog::ShowHandler settingsDialogShowHandler;
    SettingsDialogPlatformHooks settingsDialogPlatformHooks;
    std::function<bool(const WinVTakeoverRequest&)> confirmWinVTakeover;
    std::function<bool()> isSystemWinVDisabled;
    std::function<bool()> disableSystemWinV;
    std::function<bool()> restoreSystemWinV;
    std::function<void()> requestExit;
    std::function<void(Application&)> onShutdown;
    std::function<void(const std::wstring& message, const std::wstring& title)> showMessage;
};

class Application {
public:
    static constexpr int kToggleHotkeyId = 1;
    static constexpr UINT kMaintenanceReadyMessage = WM_APP + 0x363;
    static constexpr UINT_PTR kTrayRecoveryTimerId = 0x5744;
    using RuntimeMessageRouter = std::function<bool(HWND ownerWindow, UINT message, WPARAM wParam, LPARAM lParam)>;
    using DatabaseExportHandler = std::function<DatabaseExportResult(const std::wstring& destinationDirectory)>;
    using HistoryClearHandler = std::function<HistoryClearResult(HistoryClearScope scope)>;
    using ImageCleanupHandler = std::function<ImageCleanupResult()>;

    explicit Application(HINSTANCE instance = nullptr, Settings settings = Settings::Defaults(),
                         ApplicationHooks hooks = {});
    ~Application();

    static int RunEntryPoint(HINSTANCE instance);
    static int RunEntryPoint(HINSTANCE instance, const RuntimeBootstrapHooks& runtimeHooks);

    bool Initialize();
    bool Run();
    void Shutdown();
    void AttachContentModel(MainWindowContentModel* contentModel);
    void SetRuntimeMessageRouter(RuntimeMessageRouter router);
    void SetSettingsPath(std::wstring settingsPath);
    void SetDataMaintenanceHandlers(
        DatabaseExportHandler exportHandler,
        HistoryClearHandler clearHandler,
        ImageCleanupHandler cleanupHandler);
    void EnableBackgroundMaintenance();
    std::function<bool()> MaintenanceCancellationCheck() const;
    void SetRuntimeSettingsHandler(std::function<void(const Settings&)> handler);
    HWND WindowHandle() const noexcept;
    int WindowRowCount() const noexcept;
    bool HasWindowContentModel() const noexcept;
    const std::optional<DataRootMigrationRequest>& PendingDataRootMigration() const noexcept;
    std::optional<DataRootMigrationRequest> TakePendingDataRootMigration();
    bool ProcessWindowMessage(UINT message, WPARAM wParam, LPARAM lParam);
    bool ShouldHandleWindowMessage(UINT message) const noexcept;
    bool HandleTrayCommand(TrayCommand command);
    bool HandleHotkey(int hotkeyId);
    bool ExitRequested() const noexcept;

private:
    friend class RuntimeBootstrap;
    bool InstallWindowMessageBridge(HWND ownerWindow);
    void RemoveWindowMessageBridge(HWND ownerWindow);
    bool ExecuteRunLoop();
    bool AcquireSingleInstance();
    bool CreateMainWindow();
    HWND MainWindowHandle() const;
    bool CreateTrayIcon(HWND ownerWindow);
    bool RegisterToggleHotkey(HWND ownerWindow);
    void RestoreTrayIcon();
    bool OpenSettingsDialog();
    bool EnsureWinVPolicyReady();
    bool RestoreWinVPolicyIfOwned();
    std::wstring CurrentDataRoot() const;
    void RequestExitForDataRootMigration(std::wstring targetDataRoot);
    void ShowMessage(const std::wstring& message, const std::wstring& title) const;
    bool IsSystemWinVDisabled() const;
    bool DisableSystemWinV();
    bool RestoreSystemWinV();
    bool IsShiftPressed() const;
    bool IsControlPressed() const;
    struct MaintenanceOutcome {
        bool refresh = false;
        std::vector<std::wstring> messages;
    };
    using MaintenanceTask = std::function<MaintenanceOutcome()>;
    MaintenanceTask BuildMaintenanceTask(const SettingsDialogState& state) const;
    void QueueMaintenance(MaintenanceTask task);
    void CompleteMaintenance(MaintenanceOutcome outcome);

    HINSTANCE instance_ = nullptr;
    Settings settings_;
    ApplicationHooks hooks_;
    SingleInstance singleInstance_{};
    const SingleInstance* bootstrapInstance_ = nullptr;
    MainWindow mainWindow_{};
    PreviewWindow previewWindow_{};
    TrayIcon trayIcon_{};
    unsigned int trayRecoveryAttempts_ = 0;
    HotkeyManager hotkeys_{};
    RuntimeMessageRouter runtimeMessageRouter_{};
    DatabaseExportHandler databaseExportHandler_{};
    HistoryClearHandler historyClearHandler_{};
    ImageCleanupHandler imageCleanupHandler_{};
    std::optional<DataRootMigrationRequest> pendingDataRootMigration_{};
    std::wstring settingsPath_{};
    bool windowMessageBridgeInstalled_ = false;
    bool initialized_ = false;
    bool running_ = false;
    bool exitRequested_ = false;
    bool backgroundMaintenance_ = false;
    bool maintenanceBusy_ = false;
    StorageWorker maintenanceWorker_;
    std::mutex maintenanceMutex_;
    std::optional<MaintenanceOutcome> maintenanceOutcome_;
    std::shared_ptr<std::atomic<bool>> maintenanceCanceled_ = std::make_shared<std::atomic<bool>>(false);
    std::function<void(const Settings&)> runtimeSettingsHandler_;
    std::optional<std::wstring> migrateAfterMaintenance_;
};

}  // namespace winclipboardx
