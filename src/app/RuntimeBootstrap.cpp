#include "app/RuntimeBootstrap.h"
#include "ui/UiLanguage.h"

#include <filesystem>
#include <utility>

#include "app/AppPaths.h"
#include "app/BackgroundPageLoader.h"
#include "app/ClipboardController.h"
#include "app/DataDirectoryMigration.h"
#include "app/DataRootLocator.h"
#include "app/RuntimeServices.h"
#include "core/PasteService.h"
#include "storage/Database.h"
#include "storage/DataMaintenance.h"
#include "storage/FavoritesRepository.h"
#include "storage/HistoryRepository.h"
#include "ui/MainWindowContentModel.h"

namespace winclipboardx {
namespace {

struct InvalidDataDirectory {};

std::wstring ResolveDataDirectory(const RuntimeBootstrapHooks& hooks) {
    if (hooks.dataDirectory) {
        return hooks.dataDirectory();
    }

    return DataRootLocator::ResolveActiveDataDirectory(
        AppPaths::BootstrapPath(),
        AppPaths::DefaultDataDirectory());
}

Settings ResolveSettings(const RuntimeBootstrapHooks& hooks, const std::wstring& settingsPath) {
    if (hooks.loadSettings) {
        return hooks.loadSettings(settingsPath);
    }

    return Settings::LoadFromFile(settingsPath);
}

bool UsesLegacyPrepareHook(const RuntimeBootstrapHooks& hooks) {
    return !hooks.openDatabase && static_cast<bool>(hooks.prepareDatabase);
}

bool PrepareDatabase(const RuntimeBootstrapHooks& hooks, const std::wstring& databasePath) {
    if (hooks.prepareDatabase) {
        return hooks.prepareDatabase(databasePath);
    }

    return true;
}

std::unique_ptr<Database> OpenDatabase(const RuntimeBootstrapHooks& hooks, const std::wstring& databasePath) {
    if (hooks.openDatabase) {
        return hooks.openDatabase(databasePath);
    }

    if (UsesLegacyPrepareHook(hooks)) {
        return nullptr;
    }

    return Database::OpenFile(databasePath);
}

std::unique_ptr<Application> CreateApplication(const RuntimeBootstrapHooks& hooks, HINSTANCE instance,
                                               const RuntimeBootstrapPlan& plan) {
    if (hooks.createApplication) {
        return hooks.createApplication(instance, plan);
    }

    return std::make_unique<Application>(instance, plan.settings);
}

bool InitializeApplication(const RuntimeBootstrapHooks& hooks, Application& application) {
    if (hooks.initializeApplication) {
        return hooks.initializeApplication(application);
    }

    return application.Initialize();
}

bool RunApplication(const RuntimeBootstrapHooks& hooks, Application& application) {
    if (hooks.runApplication) {
        return hooks.runApplication(application);
    }

    return application.Run();
}

DataDirectoryMigrationResult MigrateDataRoot(const RuntimeBootstrapHooks& hooks, const DataRootMigrationRequest& request) {
    if (hooks.migrateDataRoot) {
        return {hooks.migrateDataRoot(request), L""};
    }

    return DataDirectoryMigration::MoveDataRoot(request.sourceDataRoot, request.targetDataRoot);
}

bool SaveActiveDataRoot(const RuntimeBootstrapHooks& hooks, const std::wstring& activeDataRoot) {
    if (hooks.saveActiveDataRoot) {
        return hooks.saveActiveDataRoot(activeDataRoot);
    }

    return DataRootLocator::SaveActiveDataDirectory(AppPaths::BootstrapPath(), activeDataRoot);
}

void ShowMessage(const RuntimeBootstrapHooks& hooks, const std::wstring& message, const std::wstring& title) {
    if (hooks.showMessage) {
        hooks.showMessage(message, title);
        return;
    }

    ::MessageBoxW(nullptr, message.c_str(), title.c_str(), MB_OK | MB_ICONINFORMATION);
}

std::wstring CurrentExecutablePath() {
    std::wstring buffer(static_cast<size_t>(MAX_PATH), L'\0');
    auto copied = ::GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
    while (copied >= buffer.size()) {
        buffer.resize(buffer.size() * 2, L'\0');
        copied = ::GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
    }
    buffer.resize(static_cast<size_t>(copied));
    return buffer;
}

bool RelaunchApplication(const RuntimeBootstrapHooks& hooks) {
    const auto executablePath = CurrentExecutablePath();
    if (executablePath.empty()) {
        return false;
    }

    if (hooks.relaunchApplication) {
        return hooks.relaunchApplication(executablePath);
    }

    std::wstring commandLine = L"\"" + executablePath + L"\"";
    STARTUPINFOW startupInfo{};
    startupInfo.cb = sizeof(startupInfo);
    PROCESS_INFORMATION processInfo{};
    const auto launched = ::CreateProcessW(
        executablePath.c_str(),
        commandLine.data(),
        nullptr,
        nullptr,
        FALSE,
        0,
        nullptr,
        nullptr,
        &startupInfo,
        &processInfo);
    if (launched == FALSE) {
        return false;
    }

    ::CloseHandle(processInfo.hProcess);
    ::CloseHandle(processInfo.hThread);
    return true;
}

std::unique_ptr<RuntimeServices> CreateRuntimeServices(const RuntimeBootstrapHooks& hooks) {
    if (hooks.createRuntimeServices) {
        return hooks.createRuntimeServices();
    }

    return std::make_unique<RuntimeServices>();
}

bool StartRuntimeServices(
    const RuntimeBootstrapHooks& hooks,
    RuntimeServices& runtimeServices,
    const RuntimeBootstrapPlan& plan,
    HWND ownerWindow,
    std::unique_ptr<Database>* database) {
    if (hooks.startRuntimeServices) {
        return hooks.startRuntimeServices(runtimeServices, plan, ownerWindow);
    }

    if (database == nullptr || database->get() == nullptr) {
        return true;
    }

    RuntimeServicesOptions options;
    options.databasePath = plan.databasePath;
    options.clipboardMessageWindow = ownerWindow;
    options.clipboardCapture.historyLimit = plan.settings.historyLimit;
    options.clipboardCapture.replaceRecentDuplicates = plan.settings.ignoreDuplicates;
    if (hooks.configureRuntimeServicesOptions) {
        hooks.configureRuntimeServicesOptions(options, plan);
    }

    const auto prefersOwnDatabaseOpen =
        runtimeServices.HasCustomDatabaseOpenHook() && !static_cast<bool>(hooks.openDatabase);
    if (database != nullptr && database->get() != nullptr && !prefersOwnDatabaseOpen) {
        return runtimeServices.StartWithDatabase(std::move(*database), options);
    }

    if (UsesLegacyPrepareHook(hooks)) {
        return true;
    }

    return runtimeServices.Start(options);
}

void StopRuntimeServices(const RuntimeBootstrapHooks& hooks, RuntimeServices* runtimeServices) {
    if (runtimeServices == nullptr) {
        return;
    }

    if (hooks.stopRuntimeServices) {
        hooks.stopRuntimeServices(*runtimeServices);
        return;
    }

    runtimeServices->Stop();
}

}  // namespace

RuntimeBootstrap::RuntimeBootstrap(RuntimeBootstrapHooks hooks) : hooks_(std::move(hooks)) {}

RuntimeBootstrapPlan RuntimeBootstrap::ComposePlan() const {
    RuntimeBootstrapPlan plan;
    plan.dataDirectory = ResolveDataDirectory(hooks_);
    if (!std::filesystem::path(plan.dataDirectory).is_absolute()) throw InvalidDataDirectory{};
    plan.settingsPath = AppPaths::SettingsPathForTest(plan.dataDirectory);
    plan.databasePath = AppPaths::DatabasePathForTest(plan.dataDirectory);
    plan.settings = ResolveSettings(hooks_, plan.settingsPath);
    return plan;
}

int RuntimeBootstrap::Run(HINSTANCE instance) const {
    try {
        SingleInstance startupInstance(hooks_.singleInstance);
        if (!startupInstance.Acquire()) return 1;
        auto plan = ComposePlan();
        SetUiLanguage(plan.settings.uiLanguage);
        const bool backgroundOperations = !hooks_.openDatabase && !hooks_.createApplication &&
            !hooks_.runApplication && !UsesLegacyPrepareHook(hooks_);
        std::unique_ptr<RuntimeServices> runtimeServices;

        if (UsesLegacyPrepareHook(hooks_) && !PrepareDatabase(hooks_, plan.databasePath)) {
            return 1;
        }

        auto database = OpenDatabase(hooks_, plan.databasePath);
        if (!UsesLegacyPrepareHook(hooks_) && !database) {
            return 1;
        }

        runtimeServices = CreateRuntimeServices(hooks_);
        auto application = CreateApplication(hooks_, instance, plan);
        if (!application) {
            StopRuntimeServices(hooks_, runtimeServices.get());
            return 1;
        }
        application->bootstrapInstance_ = &startupInstance;
        if (runtimeServices) {
            const auto cancelMaintenance = application->MaintenanceCancellationCheck();
            const auto withDatabase = [services = runtimeServices.get(), path = plan.databasePath,
                                       backgroundOperations, cancelMaintenance](const std::function<void(Database&)>& operation) {
                if (backgroundOperations) {
                    services->RunDataMaintenance([&] {
                        auto connection = Database::OpenFile(path, {DatabaseOpenMode::ReadWrite, false});
                        connection->SetCancellationCheck(cancelMaintenance);
                        operation(*connection);
                    });
                } else if (services->DatabaseHandle()) {
                    operation(*services->DatabaseHandle());
                }
            };
            application->SetDataMaintenanceHandlers(
                [withDatabase, backgroundOperations, path = plan.databasePath, cancelMaintenance](const std::wstring& destinationDirectory) {
                    DatabaseExportResult result{false, L"", UiText(L"Database export is unavailable in this session.", L"当前会话无法导出数据库。")};
                    if (backgroundOperations) {
                        auto connection = Database::OpenFile(path, {DatabaseOpenMode::ReadOnly, false});
                        connection->SetCancellationCheck(cancelMaintenance);
                        return DataMaintenanceService(*connection).ExportDatabase(destinationDirectory);
                    }
                    withDatabase([&](Database& connection) {
                        result = DataMaintenanceService(connection).ExportDatabase(destinationDirectory);
                    });
                    return result;
                },
                [withDatabase](const HistoryClearScope scope) {
                    HistoryClearResult result{false, 0, UiText(L"History cleanup is unavailable in this session.", L"当前会话无法清理历史记录。")};
                    withDatabase([&](Database& connection) {
                        result = DataMaintenanceService(connection).ClearHistory(scope);
                    });
                    return result;
                },
                [withDatabase, dataRoot = plan.dataDirectory]() {
                    ImageCleanupResult result{false, 0, 0, 0, 0, UiText(L"Image cleanup is unavailable in this session.", L"当前会话无法清理图片。")};
                    withDatabase([&](Database& connection) {
                        result = DataMaintenanceService(connection, dataRoot).CleanupImageArtifacts();
                    });
                    return result;
                });
            application->SetRuntimeSettingsHandler([services = runtimeServices.get()](const Settings& settings) {
                services->UpdateCaptureSettings(settings.ignoreDuplicates, settings.historyLimit);
            });
        }
        application->SetSettingsPath(plan.settingsPath);
        application->SetRuntimeMessageRouter([runtimeServices = runtimeServices.get()](
                                                 HWND ownerWindow,
                                                 UINT message,
                                                 WPARAM wParam,
                                                 LPARAM lParam) {
            if (runtimeServices == nullptr) {
                return false;
            }

            return runtimeServices->RouteClipboardWindowMessage(ownerWindow, message, wParam, lParam);
        });

        const auto initialized = InitializeApplication(hooks_, *application);
        if (!initialized) {
            application->Shutdown();
            StopRuntimeServices(hooks_, runtimeServices.get());
            return 1;
        }

        if (runtimeServices && !StartRuntimeServices(
                                    hooks_,
                                    *runtimeServices,
                                    plan,
                                    application->WindowHandle(),
                                    &database)) {
            application->Shutdown();
            StopRuntimeServices(hooks_, runtimeServices.get());
            return 1;
        }

        std::unique_ptr<HistoryRepository> historyRepository;
        std::unique_ptr<FavoritesRepository> favoritesRepository;
        std::unique_ptr<PasteService> pasteService;
        std::unique_ptr<ClipboardController> controller;
        std::unique_ptr<MainWindowContentModel> contentModel;

        if (runtimeServices && runtimeServices->DatabaseHandle() != nullptr) {
            if (backgroundOperations) runtimeServices->DatabaseHandle()->Execute("PRAGMA busy_timeout=0");
            historyRepository = std::make_unique<HistoryRepository>(*runtimeServices->DatabaseHandle());
            favoritesRepository = std::make_unique<FavoritesRepository>(*runtimeServices->DatabaseHandle());
            pasteService = std::make_unique<PasteService>(
                *historyRepository,
                runtimeServices->Clipboard(),
                application->WindowHandle());
            controller = std::make_unique<ClipboardController>(
                *historyRepository,
                *favoritesRepository,
                *pasteService);
            contentModel = std::make_unique<MainWindowContentModel>(*controller);
            if (!hooks_.openDatabase && ::IsWindow(application->WindowHandle())) {
                const auto window = application->WindowHandle();
                contentModel->EnableAsync(
                    [path = plan.databasePath] { return CreateBackgroundPageLoader(path); },
                    [window] { ::PostMessageW(window, MainWindow::kContentReadyMessage, 0, 0); });
                contentModel->SetVisible(false);
            }
            application->AttachContentModel(contentModel.get());
            runtimeServices->SetClipboardChangedObserver([contentModel = contentModel.get()] {
                if (contentModel != nullptr) {
                    contentModel->MarkDirty();
                }
            });
        }

        if (backgroundOperations) {
            application->EnableBackgroundMaintenance();
        }
        const auto ran = RunApplication(hooks_, *application);
        const auto pendingDataRootMigration = application->TakePendingDataRootMigration();
        if (contentModel) contentModel->StopAsync();
        application->AttachContentModel(nullptr);
        application->Shutdown();
        StopRuntimeServices(hooks_, runtimeServices.get());
        contentModel.reset();
        controller.reset();
        pasteService.reset();
        favoritesRepository.reset();
        historyRepository.reset();
        database.reset();
        runtimeServices.reset();
        application.reset();

        if (pendingDataRootMigration.has_value()) {
            const auto migration = MigrateDataRoot(hooks_, *pendingDataRootMigration);
            if (!migration.success) {
                ShowMessage(
                    hooks_,
                    UiText(L"WinClipboardX failed to move the data directory. The application did not restart.\n", L"WinClipboardX 无法迁移数据目录，应用未重启。\n") + migration.message,
                    UiText(L"WinClipboardX Migration Failed", L"WinClipboardX 迁移失败"));
                return 1;
            }

            if (!SaveActiveDataRoot(hooks_, pendingDataRootMigration->targetDataRoot)) {
                auto message = std::wstring(UiText(L"Could not update the startup data location.\n", L"无法更新启动时使用的数据目录。\n"));
                if (migration.sourceCleanupPending) {
                    message += UiText(L"The original data directory is intact. The verified copy is preserved at:\n", L"原数据目录保持完整，已验证的副本保留在：\n")
                        + pendingDataRootMigration->targetDataRoot;
                } else {
                    const auto rollback = DataDirectoryMigration::MoveDataRoot(
                        pendingDataRootMigration->targetDataRoot,
                        pendingDataRootMigration->sourceDataRoot);
                    message += rollback.success
                        ? UiText(L"The data directory was restored to its original location.", L"数据目录已恢复到原位置。")
                        : UiText(L"The data could not be moved back. The complete copy is preserved at:\n", L"无法将数据移回原位置，完整副本保留在：\n")
                            + pendingDataRootMigration->targetDataRoot;
                }
                ShowMessage(
                    hooks_,
                    message,
                    UiText(L"WinClipboardX Migration Failed", L"WinClipboardX 迁移失败"));
                return 1;
            }

            auto message = std::wstring(UiText(L"Data directory migration completed. Click OK to restart WinClipboardX.", L"数据目录迁移完成。点击“确定”重启 WinClipboardX。"));
            if (migration.sourceCleanupPending) {
                const auto cleanup = DataDirectoryMigration::CleanupSourceRoot(
                    pendingDataRootMigration->sourceDataRoot, pendingDataRootMigration->targetDataRoot);
                if (!cleanup.success || cleanup.sourceCleanupPending) {
                    message += UiText(L"\n\nThe new directory is ready, but some old files could not be removed:\n", L"\n\n新目录已就绪，但部分旧文件无法删除：\n")
                        + pendingDataRootMigration->sourceDataRoot + L"\n" + cleanup.message;
                }
            }
            ShowMessage(
                hooks_,
                message,
                L"WinClipboardX");
            startupInstance.Release();
            if (!RelaunchApplication(hooks_)) {
                ShowMessage(
                    hooks_,
                    UiText(L"WinClipboardX finished migrating the data directory but could not restart automatically. Please launch it again manually.", L"WinClipboardX 已完成数据目录迁移，但无法自动重启。请手动重新启动。"),
                    UiText(L"WinClipboardX Restart Failed", L"WinClipboardX 重启失败"));
                return 1;
            }
        }

        return ran ? 0 : 1;
    } catch (const InvalidDataDirectory&) {
        ShowMessage(hooks_, UiText(L"Cannot locate the data directory. Check that LocalAppData is available and the configured data directory is an absolute path.",
                                   L"无法定位数据目录。请检查 LocalAppData 是否可用，并确认配置的数据目录为绝对路径。"), L"WinClipboardX");
        return 1;
    } catch (...) {
        return 1;
    }
}

}  // namespace winclipboardx
