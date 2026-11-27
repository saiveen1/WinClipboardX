#pragma once

#include "app/ClipboardController.h"
#include <memory>

namespace winclipboardx {
struct HistoryPageTimings;

// Construct and use on the query worker; never shares a UI/capture connection.
std::unique_ptr<ClipboardPageLoader> CreateBackgroundPageLoader(const std::wstring& databasePath);
std::unique_ptr<ClipboardPageLoader> CreateInspectionPageLoader(const std::wstring& databasePath,
                                                               HistoryPageTimings* timings = nullptr);

}  // namespace winclipboardx
