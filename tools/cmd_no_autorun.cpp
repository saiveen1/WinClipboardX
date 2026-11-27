#include <windows.h>

#include <string>
#include <vector>

namespace {

std::string Quote(const std::string& arg) {
    if (arg.find_first_of(" \t\"") == std::string::npos) {
        return arg;
    }

    std::string quoted = "\"";
    for (const auto ch : arg) {
        if (ch == '"') {
            quoted += '\\';
        }
        quoted += ch;
    }
    quoted += "\"";
    return quoted;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc <= 1) {
        return 0;
    }

    std::string commandLine = "C:\\Windows\\System32\\cmd.exe /d";
    for (int index = 1; index < argc; ++index) {
        commandLine += " ";
        commandLine += Quote(argv[index]);
    }

    STARTUPINFOA startupInfo{};
    startupInfo.cb = sizeof(startupInfo);

    PROCESS_INFORMATION processInfo{};
    std::vector<char> mutableCommand(commandLine.begin(), commandLine.end());
    mutableCommand.push_back('\0');

    if (!CreateProcessA(nullptr, mutableCommand.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr,
                        &startupInfo, &processInfo)) {
        return static_cast<int>(GetLastError());
    }

    WaitForSingleObject(processInfo.hProcess, INFINITE);

    DWORD exitCode = 1;
    GetExitCodeProcess(processInfo.hProcess, &exitCode);

    CloseHandle(processInfo.hThread);
    CloseHandle(processInfo.hProcess);

    return static_cast<int>(exitCode);
}
