#pragma once

#include <functional>
#include <memory>
#include <string>

#include <windows.h>

#include "app/Application.h"
#include "app/Settings.h"

namespace winclipboardx {

class Database;
class RuntimeServices;
struct RuntimeServicesOptions;

struct RuntimeBootstrapPlan {
    std::wstring dataDirectory;
    std::wstring settingsPath;
    std::wstring databasePath;
    Settings settings = Settings::Defaults();
};

struct RuntimeBootstrapHooks {
    std::function<std::wstring()> dataDirectory;
    std::function<Settings(const std::wstring& settingsPath)> loadSettings;
    std::function<bool(const std::wstring& databasePath)> prepareDatabase;
    std::function<std::unique_ptr<Database>(const std::wstring& databasePath)> openDatabase;
    std::function<std::unique_ptr<RuntimeServices>()> createRuntimeServices;
    std::function<void(RuntimeServicesOptions& options, const RuntimeBootstrapPlan& plan)>
        configureRuntimeServicesOptions;
    std::function<bool(RuntimeServices& runtimeServices, const RuntimeBootstrapPlan& plan, HWND ownerWindow)>
        startRuntimeServices;
    std::function<void(RuntimeServices& runtimeServices)> stopRuntimeServices;
    std::function<std::unique_ptr<Application>(HINSTANCE instance,
                                               const RuntimeBootstrapPlan& plan)>
        createApplication;
    std::function<bool(Application& application)> initializeApplication;
    std::function<bool(Application& application)> runApplication;
    std::function<bool(const DataRootMigrationRequest& request)> migrateDataRoot;
    std::function<bool(const std::wstring& activeDataRoot)> saveActiveDataRoot;
    std::function<void(const std::wstring& message, const std::wstring& title)> showMessage;
    std::function<bool(const std::wstring& executablePath)> relaunchApplication;
    SingleInstanceHooks singleInstance;
};

class RuntimeBootstrap {
public:
    explicit RuntimeBootstrap(RuntimeBootstrapHooks hooks = {});

    RuntimeBootstrapPlan ComposePlan() const;
    int Run(HINSTANCE instance) const;

private:
    RuntimeBootstrapHooks hooks_;
};

}  // namespace winclipboardx
