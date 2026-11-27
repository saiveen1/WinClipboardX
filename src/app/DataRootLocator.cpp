#include "app/DataRootLocator.h"

#include <fstream>
#include <system_error>

#include <windows.h>

#include <nlohmann/json.hpp>

namespace winclipboardx {
namespace {

using json = nlohmann::json;

std::wstring FromUtf8(const std::string& value) {
    const auto required = ::MultiByteToWideChar(CP_UTF8, 0, value.c_str(), -1, nullptr, 0);
    if (required <= 0) {
        return L"";
    }

    std::wstring converted(static_cast<size_t>(required), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, value.c_str(), -1, converted.data(), required);
    converted.resize(static_cast<size_t>(required - 1));
    return converted;
}

std::string ToUtf8(const std::wstring& value) {
    const auto required = ::WideCharToMultiByte(CP_UTF8, 0, value.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (required <= 0) {
        return {};
    }

    std::string converted(static_cast<size_t>(required), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, value.c_str(), -1, converted.data(), required, nullptr, nullptr);
    converted.resize(static_cast<size_t>(required - 1));
    return converted;
}

}  // namespace

std::wstring DataRootLocator::ResolveActiveDataDirectory(
    const std::filesystem::path& bootstrapPath,
    const std::wstring& fallbackRoot) {
    const std::filesystem::path fallback(fallbackRoot);
    if (!bootstrapPath.is_absolute() || !fallback.is_absolute()) return {};
    std::ifstream input(bootstrapPath, std::ios::binary);
    if (!input.is_open()) {
        return fallback.lexically_normal().wstring();
    }

    try {
        const auto data = json::parse(input, nullptr, true, true);
        if (data.contains("active_data_root") && data.at("active_data_root").is_string()) {
            const std::filesystem::path configured(FromUtf8(data.at("active_data_root").get<std::string>()));
            return configured.is_absolute() ? configured.lexically_normal().wstring() : std::wstring{};
        }
    } catch (...) {
    }

    return fallback.lexically_normal().wstring();
}

bool DataRootLocator::SaveActiveDataDirectory(
    const std::filesystem::path& bootstrapPath,
    const std::wstring& activeRoot) {
    std::filesystem::path temporaryPath;
    try {
        const std::filesystem::path root(activeRoot);
        if (!bootstrapPath.is_absolute() || !root.is_absolute()) return false;
        const auto parentPath = bootstrapPath.parent_path();
        if (!parentPath.empty()) {
            std::filesystem::create_directories(parentPath);
        }

        temporaryPath = bootstrapPath;
        temporaryPath += L".tmp-" + std::to_wstring(::GetCurrentProcessId()) + L"-" + std::to_wstring(::GetTickCount64());
        std::ofstream output(temporaryPath, std::ios::binary | std::ios::trunc);
        if (!output.is_open()) {
            return false;
        }

        output << json{
            {"active_data_root", ToUtf8(root.lexically_normal().wstring())},
        }.dump(2);
        output.flush();
        output.close();
        const auto saved = output.good() && ::MoveFileExW(temporaryPath.c_str(), bootstrapPath.c_str(),
            MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != FALSE;
        std::error_code error;
        std::filesystem::remove(temporaryPath, error);
        return saved;
    } catch (...) {
        if (!temporaryPath.empty()) {
            std::error_code error;
            std::filesystem::remove(temporaryPath, error);
        }
        return false;
    }
}

}  // namespace winclipboardx
