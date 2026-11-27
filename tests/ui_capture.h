#pragma once

#include <filesystem>
#include <memory>
#include <string>
#include <windows.h>

namespace winclipboardx::test {

// Opt-in synthetic-window captures; normal test runs never write screenshots.
inline bool CaptureUiWindow(HWND window, const wchar_t* fileName) {
    constexpr const wchar_t* variable = L"WINCLIPBOARDX_UI_CAPTURE_DIR";
    const auto length = ::GetEnvironmentVariableW(variable, nullptr, 0);
    if (length == 0) return true;
    std::wstring directory(length, L'\0');
    const auto copied = ::GetEnvironmentVariableW(variable, directory.data(), length);
    if (copied == 0 || copied >= length) return false;
    directory.resize(copied);

    RECT bounds{};
    if (::GetWindowRect(window, &bounds) == FALSE) return false;
    const auto width = bounds.right - bounds.left;
    const auto height = bounds.bottom - bounds.top;
    if (width <= 0 || height <= 0 || width > 8192 || height > 8192) return false;

    struct Surface {
        HDC dc = nullptr;
        HBITMAP bitmap = nullptr;
        HGDIOBJ previous = nullptr;
        ~Surface() {
            if (previous != nullptr) ::SelectObject(dc, previous);
            if (bitmap != nullptr) ::DeleteObject(bitmap);
            if (dc != nullptr) ::DeleteDC(dc);
        }
    } surface;
    surface.dc = ::CreateCompatibleDC(nullptr);
    if (surface.dc == nullptr) return false;
    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = width;
    info.bmiHeader.biHeight = -height;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;
    void* pixels = nullptr;
    surface.bitmap = ::CreateDIBSection(surface.dc, &info, DIB_RGB_COLORS, &pixels, nullptr, 0);
    if (surface.bitmap == nullptr || pixels == nullptr) return false;
    surface.previous = ::SelectObject(surface.dc, surface.bitmap);
    RECT canvas{0, 0, width, height};
    ::FillRect(surface.dc, &canvas, ::GetSysColorBrush(COLOR_WINDOW));
    ::SendMessageW(window, WM_PRINT, reinterpret_cast<WPARAM>(surface.dc),
        PRF_NONCLIENT | PRF_CLIENT | PRF_ERASEBKGND | PRF_CHILDREN);
    ::GdiFlush();

    BITMAPFILEHEADER file{};
    file.bfType = 0x4d42;
    file.bfOffBits = sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER);
    const auto bytes = static_cast<DWORD>(width * height * 4);
    file.bfSize = file.bfOffBits + bytes;
    try {
        const std::filesystem::path leaf(fileName);
        if (!std::filesystem::path(directory).is_absolute() || leaf != leaf.filename() || leaf.extension() != L".bmp") return false;
        const auto h = ::CreateFileW((std::filesystem::path(directory) / leaf).c_str(), GENERIC_WRITE, 0,
            nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) return false;
        const std::unique_ptr<void, decltype(&::CloseHandle)> output(h, ::CloseHandle);
        const auto write = [h](const void* data, DWORD length) {
            DWORD written = 0;
            return ::WriteFile(h, data, length, &written, nullptr) && written == length;
        };
        return write(&file, sizeof(file)) && write(&info.bmiHeader, sizeof(info.bmiHeader)) && write(pixels, bytes);
    } catch (...) {
        return false;
    }
}

}  // namespace winclipboardx::test
