#pragma once

#include <memory>
#include <string>

namespace winclipboardx {
namespace test { class TestProfile; }

class AppPaths {
public:
    static std::wstring DefaultDataDirectory();
    static std::wstring DatabasePath();
    static std::wstring SettingsPath();
    static std::wstring BootstrapPath();

    static std::wstring DefaultDataDirectoryForTest(const std::wstring& localAppData);
    static std::wstring DatabasePathForTest(const std::wstring& baseDir);
    static std::wstring SettingsPathForTest(const std::wstring& baseDir);
    static std::wstring BootstrapPathForTest(const std::wstring& localAppData);

private:
    friend class test::TestProfile;
    static void SetLocalAppDataForTest(std::shared_ptr<const std::wstring> directory) noexcept;
};

}  // namespace winclipboardx
