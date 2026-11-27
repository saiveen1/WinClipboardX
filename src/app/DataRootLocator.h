#pragma once

#include <filesystem>
#include <string>

namespace winclipboardx {

class DataRootLocator {
public:
    static std::wstring ResolveActiveDataDirectory(
        const std::filesystem::path& bootstrapPath,
        const std::wstring& fallbackRoot);
    static bool SaveActiveDataDirectory(
        const std::filesystem::path& bootstrapPath,
        const std::wstring& activeRoot);
};

}  // namespace winclipboardx
