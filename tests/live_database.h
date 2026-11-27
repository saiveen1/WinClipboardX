#pragma once

#include <filesystem>

namespace winclipboardx::test {
void CheckDatabase(const std::filesystem::path& path);
bool CheckActiveDatabase();
} // namespace winclipboardx::test
