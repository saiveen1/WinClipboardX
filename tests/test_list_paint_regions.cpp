#include <doctest/doctest.h>

#include "ui/MainWindow.h"

#include <algorithm>
#include <cstdint>

namespace {
using namespace winclipboardx;

class PaintLoader final : public ClipboardPageLoader {
public:
    HistoryPageResult LoadHistoryPage(const ClipboardPageRequest& request) const override {
        HistoryPageResult page;
        page.request = request;
        if (!request.query.empty()) return page;
        page.totalCount = 40;
        for (int index = 0; index < page.totalCount; ++index) {
            HistoryItem item;
            item.id = index + 1;
            item.textContent = L"Synthetic paint row " + std::to_wstring(index);
            item.sourceApp = L"Synthetic source / 合成内容";
            page.items.push_back(std::move(item));
        }
        return page;
    }
    HistoryPageResult LoadImagePage(const ClipboardPageRequest& request) const override {
        return LoadHistoryPage(request);
    }
    FavoritesPageResult LoadFavoritesPage(const ClipboardPageRequest&) const override { return {}; }
    bool PasteHistoryItem(long long, bool, long long) override { return false; }
    FavoriteToggleResult ToggleFavoriteFromHistory(long long, long long) override { return {}; }
};

struct PaintSurface {
    static constexpr int width = 800;
    static constexpr int height = 900;
    static constexpr std::uint32_t sentinel = 0x00ff00ff;
    HDC dc = ::CreateCompatibleDC(nullptr);
    HBITMAP bitmap = nullptr;
    HGDIOBJ oldBitmap = nullptr;
    std::uint32_t* pixels = nullptr;
    PaintSurface() {
        BITMAPINFO info{};
        info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        info.bmiHeader.biWidth = width;
        info.bmiHeader.biHeight = -height;
        info.bmiHeader.biPlanes = 1;
        info.bmiHeader.biBitCount = 32;
        REQUIRE(dc != nullptr);
        bitmap = ::CreateDIBSection(dc, &info, DIB_RGB_COLORS,
            reinterpret_cast<void**>(&pixels), nullptr, 0);
        REQUIRE(bitmap != nullptr);
        REQUIRE(pixels != nullptr);
        oldBitmap = ::SelectObject(dc, bitmap);
        Clear();
    }
    ~PaintSurface() {
        ::SelectObject(dc, oldBitmap);
        ::DeleteObject(bitmap);
        ::DeleteDC(dc);
    }
    void Clear() {
        ::GdiFlush();
        std::fill_n(pixels, width * height, sentinel);
    }
    void Paint(MainWindow& window, HWND list, DWORD stage = CDDS_PREPAINT) {
        NMLVCUSTOMDRAW notification{};
        notification.nmcd.hdr.hwndFrom = list;
        notification.nmcd.hdr.code = NM_CUSTOMDRAW;
        notification.nmcd.dwDrawStage = stage;
        notification.nmcd.hdc = dc;
        const auto handled = window.HandleCustomDrawNotification(reinterpret_cast<LPARAM>(&notification));
        REQUIRE(handled.has_value());
        CHECK(*handled == CDRF_SKIPDEFAULT);
        ::GdiFlush();
    }
};

struct PaintFixture {
    PaintLoader loader;
    MainWindowContentModel model{loader, ClipboardPageRequest{0, 50}};
    MainWindow window;
    HWND list = nullptr;
    PaintFixture() {
        window.SetImagePreviewEnabled(false);
        REQUIRE(window.Create(::GetModuleHandleW(nullptr)));
        window.AttachContentModel(&model);
        list = ::GetDlgItem(window.Handle(), 1002);
        REQUIRE(list != nullptr);
    }
    ~PaintFixture() { window.AttachContentModel(nullptr); }
};
}

TEST_CASE("partial list painting matches a complete frame and preserves nonrectangular clip holes") {
    PaintFixture fixture;
    PaintSurface reference;
    PaintSurface partial;
    for (const auto size : {SIZE{420, 640}, SIZE{520, 720}, SIZE{360, 540}}) {
        REQUIRE(::SetWindowPos(fixture.window.Handle(), nullptr, 0, 0, size.cx, size.cy,
            SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE));
        for (const auto selected : {0, 3, 1}) {
            fixture.window.SetSelectedIndex(selected);
            reference.Clear();
            reference.Paint(fixture.window, fixture.list);
            RECT client{};
            REQUIRE(::GetClientRect(fixture.list, &client));
            const auto region = ::CreateRectRgn(15, 10, client.right - 20, 57);
            const auto second = ::CreateRectRgn(80, 140, client.right - 40, 188);
            REQUIRE(region != nullptr);
            REQUIRE(second != nullptr);
            REQUIRE(::CombineRgn(region, region, second, RGN_OR) != ERROR);
            partial.Clear();
            REQUIRE(::SelectClipRgn(partial.dc, region) != ERROR);
            partial.Paint(fixture.window, fixture.list);
            ::SelectClipRgn(partial.dc, nullptr);
            bool sameInside = true;
            bool untouchedOutside = true;
            for (int y = 0; y < client.bottom; ++y) {
                for (int x = 0; x < client.right; ++x) {
                    const auto pixel = y * PaintSurface::width + x;
                    if (::PtInRegion(region, x, y))
                        sameInside &= (partial.pixels[pixel] & 0xffffff) == (reference.pixels[pixel] & 0xffffff);
                    else untouchedOutside &= partial.pixels[pixel] == PaintSurface::sentinel;
                }
            }
            CHECK(sameInside);
            CHECK(untouchedOutside);
            ::DeleteObject(second);
            ::DeleteObject(region);
        }
    }
    RECT firstRow{};
    REQUIRE(ListView_GetItemRect(fixture.list, 0, &firstRow, LVIR_BOUNDS));
    partial.Clear();
    partial.Paint(fixture.window, fixture.list, CDDS_ITEMPREPAINT); // No preceding frame fill.
    CHECK(::GetPixel(partial.dc, firstRow.left + 1, firstRow.top + 1) == RGB(240, 244, 249));

    fixture.window.SetSearch(L"empty");
    partial.Clear();
    partial.Paint(fixture.window, fixture.list);
    CHECK((partial.pixels[250 * PaintSurface::width + 30] & 0xffffff) == 0x00f0f4f9);
    CHECK_FALSE(::IsWindowVisible(fixture.window.Handle()));
}

TEST_CASE("list paint buffers do not accumulate GDI resources across repaints resizes and native destruction") {
    PaintFixture fixture;
    PaintSurface surface;
    surface.Paint(fixture.window, fixture.list);
    const auto resources = ::GetGuiResources(::GetCurrentProcess(), GR_GDIOBJECTS);
    for (int frame = 0; frame < 20; ++frame) {
        fixture.window.SetSelectedIndex(frame % 6);
        const int width = frame % 2 ? 480 : 420;
        REQUIRE(::SetWindowPos(fixture.window.Handle(), nullptr, 0, 0, width, 640,
            SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE));
        surface.Paint(fixture.window, fixture.list);
    }
    CHECK(::GetGuiResources(::GetCurrentProcess(), GR_GDIOBJECTS) <= resources + 2);
    const auto beforeDestroy = ::GetGuiResources(::GetCurrentProcess(), GR_GDIOBJECTS);
    REQUIRE(::DestroyWindow(fixture.window.Handle()));
    CHECK(::GetGuiResources(::GetCurrentProcess(), GR_GDIOBJECTS) < beforeDestroy);
}
