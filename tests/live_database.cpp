#include <doctest/doctest.h>

#include <fstream>
#include "live_database.h"

namespace winclipboardx::test {
TEST_CASE("live database checks reject missing or invalid inputs without creating or repairing them") {
    const auto root = std::filesystem::temp_directory_path(); // Private test profile, never a user path.
    const auto missing = root / L"live-missing.db";
    REQUIRE_FALSE(std::filesystem::exists(missing));
    CHECK_THROWS(CheckDatabase(missing));
    CHECK_FALSE(std::filesystem::exists(missing));
    const auto invalid = root / L"live-invalid.db";
    REQUIRE_FALSE(std::filesystem::exists(invalid));
    { std::ofstream out(invalid, std::ios::binary); out << "sentinel"; REQUIRE(out.good()); }
    CHECK_THROWS(CheckDatabase(invalid));
    std::ifstream in(invalid, std::ios::binary);
    CHECK(std::string(std::istreambuf_iterator<char>(in), {}) == "sentinel");
}
} // namespace winclipboardx::test
