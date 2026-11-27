// P37 research probe. No user-desktop fallback, input injection or image capture.
#include "ui/PreviewWindow.h"

#include <commctrl.h>
#include <objbase.h>
#include <sddl.h>

#include <algorithm>
#include <chrono>
#include <exception>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>

namespace {
void require(bool ok, const char* reason) {
    if (!ok) throw std::runtime_error(reason); // Only fixed diagnostics, never data or object names.
}

struct Desktop {
    HDESK h{};
    Desktop() = default;
    Desktop(const Desktop&) = delete;
    ~Desktop() { if (h) ::CloseDesktop(h); }
    void close() {
        require(h && ::CloseDesktop(h), "P37 desktop release failed");
        h = nullptr;
    }
};

std::wstring nameOf(HDESK h) {
    wchar_t name[256]{};
    DWORD bytes{};
    require(h && ::GetUserObjectInformationW(h, UOI_NAME, name, sizeof(name), &bytes) &&
            bytes >= 2 * sizeof(wchar_t) && bytes <= sizeof(name) &&
            bytes % sizeof(wchar_t) == 0 && name[bytes / sizeof(wchar_t) - 1] == 0,
            "P37 desktop name unavailable");
    return name;
}

void attachPrivateDesktop(Desktop& desktop) {
    GUID guid{};
    wchar_t name[40]{};
    require(SUCCEEDED(::CoCreateGuid(&guid)) && ::StringFromGUID2(guid, name, 40) > 0,
            "P37 desktop name generation failed");
    // Protected DACL, owner rights only: read objects, create windows/menus, write
    // objects. No switch, hooks, enumeration, WRITE_DAC or inheritable handle.
    constexpr DWORD rights = DESKTOP_READOBJECTS | DESKTOP_CREATEWINDOW | DESKTOP_CREATEMENU | DESKTOP_WRITEOBJECTS;
    static_assert(rights == 0x87);
    PSECURITY_DESCRIPTOR sd{};
    require(::ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:P(A;;0x87;;;OW)", SDDL_REVISION_1,
            &sd, nullptr) != FALSE, "P37 desktop security unavailable");
    // Capture the create result before releasing the converted descriptor.
    SECURITY_ATTRIBUTES sa{sizeof(sa), sd, FALSE};
    ::SetLastError(ERROR_SUCCESS);
    desktop.h = ::CreateDesktopW(name, nullptr, nullptr, 0, rights, &sa);
    const DWORD createError = ::GetLastError();
    ::LocalFree(static_cast<HLOCAL>(sd));
    require(desktop.h && createError != ERROR_ALREADY_EXISTS, "P37 private desktop creation failed");
    require(::SetThreadDesktop(desktop.h) != FALSE, "P37 private desktop attach failed");
    Desktop input;
    input.h = ::OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
    const auto current = nameOf(::GetThreadDesktop(::GetCurrentThreadId()));
    const auto inputName = nameOf(input.h);
    const int cmp = ::CompareStringOrdinal(current.c_str(), -1, inputName.c_str(), -1, TRUE);
    require(current == name && nameOf(desktop.h) == current &&
            (cmp == CSTR_LESS_THAN || cmp == CSTR_GREATER_THAN), "P37 desktop isolation unverified");
}

// Independent first-page oracle: never read beyond the first page and its boundary.
std::wstring displayedPage(const std::wstring& body) {
    size_t end = (std::min)(body.size(), size_t{4096});
    if (end < body.size()) {
        wchar_t a = body[end - 1], b = body[end];
        if ((a == L'\r' && b == L'\n') || (a >= 0xd800 && a <= 0xdbff && b >= 0xdc00 && b <= 0xdfff)) --end;
    }
    std::wstring page;
    for (size_t i = 0; i < end && body[i] != L'\0'; ++i) {
        if (body[i] == L'\r' || body[i] == L'\n') {
            if (body[i] == L'\r' && i + 1 < end && body[i + 1] == L'\n') ++i;
            page += L"\r\n";
        } else page += body[i];
    }
    return page;
}

LRESULT CALLBACK countPaint(HWND edit, UINT msg, WPARAM w, LPARAM l, UINT_PTR id, DWORD_PTR ref) {
    if (msg == WM_NCDESTROY) ::RemoveWindowSubclass(edit, countPaint, id);
    const bool dirty = msg == WM_PAINT && ::GetUpdateRect(edit, nullptr, FALSE);
    const LRESULT result = ::DefSubclassProc(edit, msg, w, l);
    if (dirty && !::GetUpdateRect(edit, nullptr, FALSE)) ++*reinterpret_cast<unsigned*>(ref);
    return result;
}

double measure(HINSTANCE module, const std::shared_ptr<const std::wstring>& body) {
    unsigned painted{}; // Outlives preview and its child subclass, even on exceptions.
    winclipboardx::PreviewWindow preview;
    require(preview.Create(module) && preview.Handle(), "P37 preview creation failed");
    // Create the native EDIT and paging controls before timing. Distinct placeholder
    // ownership prevents ShowText's same-body first-page reuse, including for empty text.
    const RECT anchor{0, 0, 1, 1};
    preview.ShowText(L"", std::make_shared<const std::wstring>(4097, L'.'), anchor);
    HWND edit = ::FindWindowExW(preview.Handle(), nullptr, L"EDIT", nullptr);
    HWND prev = ::FindWindowExW(preview.Handle(), nullptr, L"BUTTON", nullptr);
    require(edit && prev && ::FindWindowExW(preview.Handle(), prev, L"BUTTON", nullptr) &&
            ::GetWindowThreadProcessId(edit, nullptr) == ::GetCurrentThreadId(), "P37 preview controls unavailable");
    preview.Hide();
    require(::SetWindowSubclass(edit, countPaint, 1, reinterpret_cast<DWORD_PTR>(&painted)) != FALSE,
            "P37 paint observation unavailable");

    using Clock = std::chrono::steady_clock;
    const auto start = Clock::now();
    preview.ShowText(L"", body, anchor);
    const unsigned before = painted;
    const BOOL redrawn = ::RedrawWindow(edit, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_UPDATENOW);
    const auto stop = Clock::now();
    require(redrawn && painted > before && ::IsWindowVisible(edit) && preview.Content().textBody == body,
            "P37 body paint unverified");
    const auto expected = displayedPage(*body);
    std::wstring actual(expected.size() + 2, L'\xffff'); // One extra unit detects a longer matching prefix.
    auto length = ::GetWindowTextW(edit, actual.data(), static_cast<int>(actual.size()));
    require(static_cast<size_t>(length) == expected.size() && actual[length] == 0 &&
            std::equal(expected.begin(), expected.end(), actual.begin()), "P37 displayed page mismatch");
    return std::chrono::duration<double, std::milli>(stop - start).count();
}

// The production class is registered for our module. Do not leave a DLL procedure
// registered beyond the sample, or unregister another user's pre-existing class.
double privateSample(const std::shared_ptr<const std::wstring>& body) {
    static std::mutex classLock;
    std::lock_guard<std::mutex> lock(classLock);
    static const wchar_t address{};
    HMODULE module{};
    require(::GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            &address, &module) != FALSE, "P37 module unavailable");
    const wchar_t* cls = L"WinClipboardX.PreviewWindow";
    WNDCLASSW wc{};
    require(!::GetClassInfoW(module, cls, &wc), "P37 preview class already in use");
    double ms{};
    try { ms = measure(module, body); }
    catch (...) { ::UnregisterClassW(cls, module); throw; }
    require(::UnregisterClassW(cls, module) != FALSE, "P37 preview class release failed");
    return ms;
}
} // namespace

double p37_present(std::shared_ptr<const std::wstring> body) {
    require(body != nullptr, "P37 missing body");
    Desktop desktop; // Close only after the assigned worker has exited.
    std::exception_ptr failure;
    double ms{};
    std::thread worker([&] {
        try {
            attachPrivateDesktop(desktop);
            ms = privateSample(body);
        } catch (...) { failure = std::current_exception(); }
    });
    worker.join();
    if (desktop.h) desktop.close();
    if (failure) std::rethrow_exception(failure);
    return ms;
}

extern "C" __declspec(dllexport) int p37_ui_selftest() {
    try {
        const auto test = [](std::wstring text) { p37_present(std::make_shared<const std::wstring>(std::move(text))); };
        test(L"");
        test(std::wstring(L"a\nb\rc\r\nd\0tail", 13));
        test(std::wstring(4095, L'x') + L"\r\nnext");
        test(std::wstring(4095, L'y') + L"\U0001f680next");
        return 0;
    } catch (...) { return 1; }
}
