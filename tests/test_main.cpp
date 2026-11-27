#define DOCTEST_CONFIG_IMPLEMENT
#include <doctest/doctest.h>

#include <iostream>
#include <string_view>
#include <vector>
#include "TestProfile.h"
#include "app/DataRootLocator.h"
#include "live_database.h"

int main(int argc, char** argv) {
    bool fixturesOnly = false, liveOnly = false, metadataOnly = false;
    std::vector<const char*> args{argv[0]};
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        if (arg == "--fixtures-only") fixturesOnly = true;
        else if (arg == "--live-only") liveOnly = true;
        else {
            auto option = arg;
            if (!option.empty() && option.front() == '-') {
                option.remove_prefix(std::min(option.find_first_not_of('-'), option.size()));
                if (option.substr(0, 3) == "dt-") option.remove_prefix(3);
                const auto key = option.substr(0, option.find('='));
                if (key == "out" || key == "o") {
                    std::cerr << "File reporter output is disabled to prevent overwriting existing data.\n";
                    return 2;
                }
                for (auto flag : {"help", "h", "?", "version", "v", "list-test-cases", "ltc",
                                  "list-test-suites", "lts", "list-reporters", "lr", "count", "c"}) {
                    if (option == flag) metadataOnly = true;
                }
            }
            args.push_back(argv[i]);
        }
    }
    if (liveOnly && (fixturesOnly || args.size() != 1)) {
        std::cerr << "--live-only cannot be combined with fixture options.\n";
        return 2;
    }
    try {
        doctest::Context context(static_cast<int>(args.size()), args.data());
        if (metadataOnly && context.shouldExit()) {
            std::cerr << "[catalog] doctest lists isolated cases only; no tests or databases opened.\n";
            return context.run();
        }
        if (!fixturesOnly && args.size() != 1) {
            std::cerr << "The default suite uses the active database only. Use --fixtures-only for doctest options.\n";
            return 2;
        }
        if (!fixturesOnly) return winclipboardx::test::CheckActiveDatabase() ? 0 : 1;
        const auto root = winclipboardx::DataRootLocator::ResolveActiveDataDirectory(
            winclipboardx::AppPaths::BootstrapPath(), winclipboardx::AppPaths::DefaultDataDirectory());
        if (root.empty()) {
            std::cerr << "Cannot resolve the active data directory; check LocalAppData and the configured data root.\n";
            return 1;
        }
        winclipboardx::test::TestProfile profile(root);
        std::cerr << "[fixtures] explicitly selected isolated regressions; active database not opened.\n";
        return context.run();
    } catch (...) {
        std::cerr << "Fixture setup or execution failed; not retrying against the real profile.\n";
        return 1;
    }
}
