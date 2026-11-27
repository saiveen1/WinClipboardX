#include "../live_database.h"

#include <iostream>
#include <string_view>

int main(int argc, char** argv) {
    if (argc != 1 && !(argc == 2 && std::string_view(argv[1]) == "--live-only")) {
        std::cerr << "This runner accepts only --live-only; use winclipboardx_tests for fixtures.\n";
        return 2;
    }
    return winclipboardx::test::CheckActiveDatabase() ? 0 : 1;
}
