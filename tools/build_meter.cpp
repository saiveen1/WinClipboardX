#include <windows.h>

#include <cstdio>
#include <cwchar>
#include <string>
#include <string_view>

namespace {

constexpr DWORD kMeterError = 125;
constexpr wchar_t kMetricsDir[] = L"WINCLIPBOARDX_BUILD_METRICS_DIR";

struct Handle {
    explicit Handle(HANDLE value = nullptr) : value(value) {}
    ~Handle() { if (value) CloseHandle(value); }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    HANDLE value;
};

DWORD Fail(const wchar_t* operation, DWORD error = GetLastError(), DWORD childExit = 0) {
    std::fwprintf(stderr, L"[build-meter] %ls failed (Win32 error %lu).\n", operation, error);
    return childExit ? childExit : kMeterError;
}

bool IsBlank(wchar_t ch) { return ch == L' ' || ch == L'\t'; }

const wchar_t* SkipArgument(const wchar_t* p, bool programName = false) {
    // argv[0] has only quote grouping; later arguments also escape quotes with backslashes.
    bool quoted = false;
    bool escaped = false;
    for (; *p && (quoted || !IsBlank(*p)); ++p) {
        if (*p == L'"' && !escaped) {
            if (!programName && quoted && p[1] == L'"') ++p;
            else quoted = !quoted;
        }
        escaped = !programName && *p == L'\\' && !escaped;
    }
    while (IsBlank(*p)) ++p;
    return p;
}

bool CopyStandardHandle(DWORD which, HANDLE* copy) {
    HANDLE source = GetStdHandle(which);
    if (!source || source == INVALID_HANDLE_VALUE) return true;
    HANDLE self = GetCurrentProcess();
    return DuplicateHandle(self, source, self, copy, 0, TRUE, DUPLICATE_SAME_ACCESS);
}

std::string JsonString(std::wstring_view text) {
    constexpr char hex[] = "0123456789abcdef";
    std::string result = "\"";
    for (unsigned ch : text) {
        if (ch == '"' || ch == '\\') result += '\\';
        if (ch >= 0x20 && ch <= 0x7e) {
            result += static_cast<char>(ch);
        } else {
            result += "\\u";
            for (int shift = 12; shift >= 0; shift -= 4) result += hex[(ch >> shift) & 15];
        }
    }
    return result + '"';
}

std::wstring_view OutputArgument(int argc, wchar_t** argv) {
    std::wstring_view output;
    // Only inspect the visible `-o <file>` used by the build rules; never open response files.
    for (int i = 3; i + 1 < argc; ++i) {
        if (std::wstring_view(argv[i]) == L"-o") output = argv[++i];
    }
    if (!output.empty() && (output.front() == L'/' || output.front() == L'\\' ||
                            (output.size() > 1 && output[1] == L':'))) {
        const auto slash = output.find_last_of(L"/\\");
        output.remove_prefix(slash == output.npos ? 2 : slash + 1);
    }
    return output;
}

DWORD Publish(const std::wstring& base, const std::string& json) {
    const auto temp = base + L".tmp";
    const auto final = base + L".json";
    HANDLE file = CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return GetLastError();

    const auto size = static_cast<DWORD>(json.size());
    DWORD written = 0;
    DWORD error = ERROR_SUCCESS;
    if (!WriteFile(file, json.data(), size, &written, nullptr)) error = GetLastError();
    else if (written != size) error = ERROR_WRITE_FAULT;
    if (!CloseHandle(file) && !error) error = GetLastError();
    if (!error && !MoveFileExW(temp.c_str(), final.c_str(), 0)) error = GetLastError();
    if (error) DeleteFileW(temp.c_str());
    return error;
}

DWORD FinishJob(HANDLE job, HANDLE port, JOBOBJECT_BASIC_AND_IO_ACCOUNTING_INFORMATION& accounting) {
    for (;;) {
        if (!QueryInformationJobObject(job, JobObjectBasicAndIoAccountingInformation,
                                       &accounting, sizeof(accounting), nullptr)) return GetLastError();
        if (!accounting.BasicInfo.ActiveProcesses) return ERROR_SUCCESS;

        // Normally wake on the last exit. Notifications are not guaranteed; recheck on timeout.
        DWORD message;
        ULONG_PTR key;
        OVERLAPPED* payload;
        do {
            if (!GetQueuedCompletionStatus(port, &message, &key, &payload, 250)) {
                const DWORD error = GetLastError();
                if (error != WAIT_TIMEOUT) return error;
                break;
            }
        } while (message != JOB_OBJECT_MSG_ACTIVE_PROCESS_ZERO);
    }
}

DWORD Run(int argc, wchar_t** argv) {
    if (argc < 3 || !*argv[2]) {
        std::fputs("Usage: build_meter <stage> <program> [args...]\n", stderr);
        return kMeterError;
    }
    // Do not reconstruct or expand the child's command line (including response arguments).
    std::wstring commandLine = SkipArgument(SkipArgument(GetCommandLineW(), true));

    SetLastError(ERROR_SUCCESS);
    const DWORD needed = GetEnvironmentVariableW(kMetricsDir, nullptr, 0);
    const bool measured = needed != 0;
    if (!measured && GetLastError() != ERROR_ENVVAR_NOT_FOUND) {
        const DWORD error = GetLastError();
        return Fail(L"read metrics directory setting", error ? error : ERROR_INVALID_PARAMETER);
    }
    std::wstring directory;
    if (measured) {
        directory.resize(needed);
        const DWORD length = GetEnvironmentVariableW(kMetricsDir, directory.data(), needed);
        if (!length || length >= needed) return Fail(L"read metrics directory setting", ERROR_INVALID_PARAMETER);
        directory.resize(length);
        if (directory.back() != L'/' && directory.back() != L'\\' &&
            !(length == 2 && directory.back() == L':')) directory += L'\\';
    }

    Handle job(measured ? CreateJobObjectW(nullptr, nullptr) : nullptr);
    if (measured && !job.value) return Fail(L"create job");
    Handle port(measured ? CreateIoCompletionPort(INVALID_HANDLE_VALUE, nullptr, 0, 1) : nullptr);
    if (measured && !port.value) return Fail(L"create job completion port");
    LARGE_INTEGER frequency{}, start{}, end{};
    if (measured) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
        limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (!SetInformationJobObject(job.value, JobObjectExtendedLimitInformation, &limits, sizeof(limits))) {
            return Fail(L"configure job limits");
        }
        JOBOBJECT_ASSOCIATE_COMPLETION_PORT association{job.value, port.value};
        if (!SetInformationJobObject(job.value, JobObjectAssociateCompletionPortInformation,
                                     &association, sizeof(association))) return Fail(L"associate job completion port");
        if (!QueryPerformanceFrequency(&frequency)) return Fail(L"query performance frequency");
    }

    Handle input, output, error;
    if (!CopyStandardHandle(STD_INPUT_HANDLE, &input.value) ||
        !CopyStandardHandle(STD_OUTPUT_HANDLE, &output.value) ||
        !CopyStandardHandle(STD_ERROR_HANDLE, &error.value)) return Fail(L"inherit child standard streams");
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdInput = input.value;
    startup.hStdOutput = output.value;
    startup.hStdError = error.value;
    PROCESS_INFORMATION child{};
    if (!CreateProcessW(nullptr, commandLine.data(), nullptr, nullptr, TRUE,
                        measured ? CREATE_SUSPENDED : 0, nullptr, nullptr, &startup, &child)) {
        return Fail(L"create child process");
    }
    Handle process(child.hProcess), thread(child.hThread);
    if (measured) {
        if (!AssignProcessToJobObject(job.value, process.value)) {
            const DWORD assignError = GetLastError();
            if (!TerminateProcess(process.value, kMeterError)) Fail(L"terminate unassigned child");
            return Fail(L"assign suspended child to job", assignError);
        }
        if (!QueryPerformanceCounter(&start)) return Fail(L"query start counter");
        if (ResumeThread(thread.value) == DWORD(-1)) return Fail(L"resume child process");
    }

    if (WaitForSingleObject(process.value, INFINITE) != WAIT_OBJECT_0) return Fail(L"wait for child process");
    DWORD childExit;
    if (!GetExitCodeProcess(process.value, &childExit)) return Fail(L"read child exit code");
    if (!measured) return childExit;

    JOBOBJECT_BASIC_AND_IO_ACCOUNTING_INFORMATION accounting{};
    if (const DWORD status = FinishJob(job.value, port.value, accounting)) {
        return Fail(L"finish job accounting", status, childExit);
    }
    if (!QueryPerformanceCounter(&end)) return Fail(L"query end counter", GetLastError(), childExit);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    if (!QueryInformationJobObject(job.value, JobObjectExtendedLimitInformation, &limits, sizeof(limits), nullptr)) {
        return Fail(L"read job peak commit", GetLastError(), childExit);
    }

    const double msPerTick = 1000.0 / frequency.QuadPart;
    const auto& cpu = accounting.BasicInfo;
    const auto& io = accounting.IoInfo;
    const auto json = "{\"stage\":" + JsonString(argv[1]) +
        ",\"startMs\":" + std::to_string(start.QuadPart * msPerTick) +
        ",\"endMs\":" + std::to_string(end.QuadPart * msPerTick) +
        ",\"cpuMs\":" + std::to_string((cpu.TotalUserTime.QuadPart + cpu.TotalKernelTime.QuadPart) / 10000.0) +
        ",\"peakCommitBytes\":" + std::to_string(limits.PeakJobMemoryUsed) +
        ",\"readBytes\":" + std::to_string(io.ReadTransferCount) +
        ",\"writeBytes\":" + std::to_string(io.WriteTransferCount) +
        ",\"exitCode\":" + std::to_string(childExit) +
        ",\"output\":" + JsonString(OutputArgument(argc, argv)) + "}\n";
    const auto base = directory + L"edge-" + std::to_wstring(GetCurrentProcessId()) +
        L"-" + std::to_wstring(end.QuadPart);
    if (const DWORD status = Publish(base, json)) return Fail(L"publish metrics record", status, childExit);
    return childExit;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    ExitProcess(Run(argc, argv));
}
