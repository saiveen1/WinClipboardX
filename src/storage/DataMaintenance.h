#pragma once

#include "app/DataMaintenance.h"
#include "storage/Database.h"

#include <string>

namespace winclipboardx {

class DataMaintenanceService {
public:
    explicit DataMaintenanceService(Database& db, std::wstring storeRoot = L"");

    DatabaseExportResult ExportDatabase(const std::wstring& destinationDirectory) const;
    HistoryClearResult ClearHistory(HistoryClearScope scope) const;
    ImageCleanupResult CleanupImageArtifacts() const;
    // Explicit maintenance; caller backs up the database and runs off the UI.
    // Only byte-equivalent text is merged. Metadata of removed rows is archived.
    TextDeduplicationResult MergeExactTextHistory() const;

private:
    Database& db_;
    std::wstring storeRoot_;
};

}  // namespace winclipboardx
