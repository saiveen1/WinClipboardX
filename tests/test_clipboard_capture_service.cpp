#include <doctest/doctest.h>
#include "core/ContentFingerprint.h"

#include "app/ClipboardCaptureService.h"
#include "storage/Database.h"
#include "storage/HistoryRepository.h"

#include <algorithm>
#include <memory>
#include <optional>
#include <vector>

namespace {

struct FakeClipboardReadApi {
    std::wstring text = L"";
    bool openResult = true;
    bool formatAvailable = true;
    HANDLE dataHandle = reinterpret_cast<HANDLE>(0xCAFE);
    int openCalls = 0;
    int closeCalls = 0;
    int formatChecks = 0;
    int getDataCalls = 0;
    int lockCalls = 0;
    int unlockCalls = 0;
    std::vector<UINT> requestedFormats;
    std::vector<HANDLE> unlockedHandles;

    winclipboardx::ClipboardReadApiHooks MakeHooks() {
        winclipboardx::ClipboardReadApiHooks hooks;
        hooks.openClipboard = [this](HWND) {
            ++openCalls;
            return openResult;
        };
        hooks.closeClipboard = [this]() {
            ++closeCalls;
            return true;
        };
        hooks.isFormatAvailable = [this](UINT format) {
            ++formatChecks;
            requestedFormats.push_back(format);
            return formatAvailable;
        };
        hooks.getClipboardData = [this](UINT format) {
            ++getDataCalls;
            requestedFormats.push_back(format);
            return dataHandle;
        };
        hooks.clipboardDataSize = [this](HANDLE) { return (text.size() + 1) * sizeof(wchar_t); };
        hooks.lockClipboardData = [this](HANDLE handle) {
            ++lockCalls;
            requestedFormats.push_back(handle == dataHandle ? CF_UNICODETEXT : 0U);
            return text.c_str();
        };
        hooks.unlockClipboardData = [this](HANDLE handle) {
            ++unlockCalls;
            unlockedHandles.push_back(handle);
        };
        return hooks;
    }
};

}  // namespace

TEST_CASE("clipboard capture service ingests provided text into history") {
    auto db = winclipboardx::Database::OpenInMemory();
    std::vector<std::optional<std::wstring>> providedTexts{std::optional<std::wstring>(L"Alpha")};
    std::vector<long long> timestamps{100};
    std::size_t textIndex = 0;
    std::size_t timestampIndex = 0;

    winclipboardx::ClipboardCaptureOptions options;
    options.readText = [&]() { return providedTexts.at(textIndex++); };
    options.now = [&]() { return timestamps.at(timestampIndex++); };

    winclipboardx::ClipboardCaptureService service(*db, options);

    const auto result = service.CaptureCurrentText();

    CHECK(result.inserted == true);
    CHECK(result.replacedRecentDuplicate == false);
    CHECK(result.historyId > 0);

    winclipboardx::HistoryRepository history(*db);
    const auto page = history.ListPage(0, 10, L"");
    REQUIRE(page.size() == 1);
    CHECK(page[0].textContent == L"Alpha");
    CHECK(page[0].dedupKey == winclipboardx::ContentFingerprint::ForText(page[0].textContent));
    CHECK(page[0].createdAt == 100);
    CHECK(page[0].updatedAt == 100);
}

TEST_CASE("clipboard capture service moves exact duplicate text to the top while keeping its identity") {
    auto db = winclipboardx::Database::OpenInMemory();
    std::vector<std::optional<std::wstring>> providedTexts{
        std::optional<std::wstring>(L"Alpha"),
        std::optional<std::wstring>(L"Beta"),
        std::optional<std::wstring>(L"Alpha"),
    };
    std::vector<long long> timestamps{100, 200, 300};
    std::size_t textIndex = 0;
    std::size_t timestampIndex = 0;

    winclipboardx::ClipboardCaptureOptions options;
    options.readText = [&]() { return providedTexts.at(textIndex++); };
    options.now = [&]() { return timestamps.at(timestampIndex++); };

    winclipboardx::ClipboardCaptureService service(*db, options);

    const auto first = service.CaptureCurrentText();
    const auto second = service.CaptureCurrentText();
    const auto third = service.CaptureCurrentText();

    CHECK(first.inserted == true);
    CHECK(first.replacedRecentDuplicate == false);
    CHECK(second.inserted == true);
    CHECK(second.replacedRecentDuplicate == false);
    CHECK(third.inserted == false);
    CHECK(third.updatedExisting == true);
    CHECK(third.replacedRecentDuplicate == true);
    CHECK(third.historyId == first.historyId);

    winclipboardx::HistoryRepository history(*db);
    const auto page = history.ListPage(0, 10, L"");
    REQUIRE(page.size() == 2);
    CHECK(page[0].textContent == L"Alpha");
    CHECK(page[0].dedupKey == winclipboardx::ContentFingerprint::ForText(page[0].textContent));
    CHECK(page[0].orderRank == 300);
    CHECK(page[1].textContent == L"Beta");
}

TEST_CASE("clipboard capture service can keep duplicates and trim history to the configured limit") {
    auto db = winclipboardx::Database::OpenInMemory();
    std::vector<std::optional<std::wstring>> providedTexts{
        std::optional<std::wstring>(L"Alpha"),
        std::optional<std::wstring>(L"ALPHA"),
        std::optional<std::wstring>(L"Beta"),
        std::optional<std::wstring>(L"Gamma"),
    };
    std::vector<long long> timestamps{100, 200, 300, 400};
    std::size_t textIndex = 0;
    std::size_t timestampIndex = 0;

    winclipboardx::ClipboardCaptureOptions options;
    options.readText = [&]() { return providedTexts.at(textIndex++); };
    options.now = [&]() { return timestamps.at(timestampIndex++); };
    options.replaceRecentDuplicates = false;
    options.historyLimit = 2U;

    winclipboardx::ClipboardCaptureService service(*db, options);

    CHECK(service.CaptureCurrentText().inserted == true);
    CHECK(service.CaptureCurrentText().inserted == true);
    CHECK(service.CaptureCurrentText().inserted == true);
    CHECK(service.CaptureCurrentText().inserted == true);

    winclipboardx::HistoryRepository history(*db);
    const auto page = history.ListPage(0, 10, L"");
    REQUIRE(page.size() == 2);
    CHECK(page[0].textContent == L"Gamma");
    CHECK(page[1].textContent == L"Beta");
}

TEST_CASE("clipboard capture service ignores missing injected clipboard text") {
    auto db = winclipboardx::Database::OpenInMemory();

    winclipboardx::ClipboardCaptureOptions options;
    options.readText = []() { return std::optional<std::wstring>{}; };
    options.now = []() { return 100LL; };

    winclipboardx::ClipboardCaptureService service(*db, options);

    const auto result = service.CaptureCurrentText();

    CHECK(result.inserted == false);
    CHECK(result.replacedRecentDuplicate == false);
    CHECK(result.historyId == 0);

    winclipboardx::HistoryRepository history(*db);
    CHECK(history.ListPage(0, 10, L"").empty());
}

TEST_CASE("clipboard capture service reads unicode text through clipboard api hooks when no provider is injected") {
    auto db = winclipboardx::Database::OpenInMemory();
    FakeClipboardReadApi clipboard;
    clipboard.text = L"你好 Clipboard";

    winclipboardx::ClipboardCaptureOptions options;
    options.now = []() { return 321LL; };
    options.clipboardReadApi = clipboard.MakeHooks();
    REQUIRE(static_cast<bool>(options.clipboardReadApi.openClipboard) == true);
    REQUIRE(static_cast<bool>(options.clipboardReadApi.isFormatAvailable) == true);
    REQUIRE(static_cast<bool>(options.clipboardReadApi.getClipboardData) == true);
    REQUIRE(static_cast<bool>(options.clipboardReadApi.lockClipboardData) == true);
    REQUIRE(static_cast<bool>(options.clipboardReadApi.unlockClipboardData) == true);

    winclipboardx::ClipboardCaptureService service(*db, options);

    const auto result = service.CaptureCurrentText();

    CHECK(result.inserted == true);
    CHECK(result.replacedRecentDuplicate == false);
    CHECK(result.historyId > 0);
    CHECK(clipboard.openCalls == 1);
    CHECK(clipboard.closeCalls == 1);
    CHECK(clipboard.formatChecks == 1);
    CHECK(clipboard.getDataCalls == 1);
    CHECK(clipboard.lockCalls == 1);
    CHECK(clipboard.unlockCalls == 1);
    CHECK(clipboard.requestedFormats == std::vector<UINT>{CF_UNICODETEXT, CF_UNICODETEXT, CF_UNICODETEXT});
    CHECK(clipboard.unlockedHandles == std::vector<HANDLE>{clipboard.dataHandle});

    winclipboardx::HistoryRepository history(*db);
    const auto page = history.ListPage(0, 10, L"");
    REQUIRE(page.size() == 1);
    CHECK(page[0].textContent == L"你好 Clipboard");
    CHECK(page[0].dedupKey == winclipboardx::ContentFingerprint::ForText(page[0].textContent));
    CHECK(page[0].createdAt == 321);
    CHECK(page[0].updatedAt == 321);
}

TEST_CASE("native clipboard text capture respects the supplied byte extent and releases ownership") {
    auto db = winclipboardx::Database::OpenInMemory();
    FakeClipboardReadApi clipboard;
    clipboard.text = std::wstring(L"ok\0padding", 10);
    auto extent = (clipboard.text.size() + 1) * sizeof(wchar_t);
    winclipboardx::ClipboardCaptureOptions options;
    options.clipboardReadApi = clipboard.MakeHooks();
    options.clipboardReadApi.clipboardDataSize = [&](HANDLE) { return extent; };
    winclipboardx::ClipboardCaptureService capture(*db, options);
    REQUIRE(capture.CaptureCurrentText().inserted);
    winclipboardx::HistoryRepository history(*db);
    const auto page = history.ListPage(0, 1, L"");
    REQUIRE(page.size() == 1);
    CHECK(page.front().textContent == L"ok");
    extent = 2 * sizeof(wchar_t) + 1;  // The terminator is not a complete code unit inside this extent.
    CHECK_FALSE(capture.CaptureCurrentText().Changed());
    extent = 0;
    CHECK_FALSE(capture.CaptureCurrentText().Changed());
    CHECK(clipboard.openCalls == clipboard.closeCalls);
    CHECK(clipboard.lockCalls == clipboard.unlockCalls);
    CHECK(history.ListPage(0, 0, L"").totalCount == 1);
}

TEST_CASE("native clipboard text capture finds the first complete NUL up to an inaccessible page") {
    using namespace winclipboardx;
    SYSTEM_INFO info{};
    ::GetSystemInfo(&info);
    const std::size_t page = info.dwPageSize;
    REQUIRE(page >= 256 * sizeof(wchar_t));
    const auto release = [](void* p) { ::VirtualFree(p, 0, MEM_RELEASE); };
    std::unique_ptr<void, decltype(release)> pages(
        ::VirtualAlloc(nullptr, 2 * page, MEM_RESERVE, PAGE_NOACCESS), release);
    REQUIRE(pages.get() != nullptr);
    REQUIRE(::VirtualAlloc(pages.get(), page, MEM_COMMIT, PAGE_READWRITE) == pages.get());
    auto* const limit = static_cast<wchar_t*>(pages.get()) + page / sizeof(wchar_t);

    auto db = Database::OpenInMemory();
    HistoryRepository history(*db);
    int inserted = 0;
    const auto check = [&](std::size_t count, std::size_t first, bool partial = false) {
        INFO("units=" << count << " first=" << first << " partial=" << partial);
        auto* text = limit - count;
        constexpr wchar_t pattern[] = {L'A', 0x0100, 0x8000, 0x0080, 0xff00, 0x4e00, 0x7fff, 0x00ff};
        for (std::size_t i = 0; i < count; ++i) text[i] = pattern[i % 8];
        text[31] = 0xd83d;
        text[32] = 0xde42;
        if (first < count) {
            text[first] = 0;
            const auto nextHalf = (first / 16 + 1) * 16;
            if (nextHalf < count) text[nextHalf] = 0;
        }
        const auto extent = count * sizeof(wchar_t) - (partial ? 1 : 0);
        const bool valid = first > 0 && first < extent / sizeof(wchar_t);
        const std::wstring expected(text, valid ? first : 0);
        FakeClipboardReadApi clipboard;
        ClipboardCaptureOptions options;
        options.replaceRecentDuplicates = false;
        options.clipboardReadApi = clipboard.MakeHooks();
        auto& hooks = options.clipboardReadApi;
        hooks.clipboardDataSize = [&](HANDLE) { return extent; };
        hooks.lockClipboardData = [&](HANDLE) { ++clipboard.lockCalls; return text; };
        hooks.unlockClipboardData = [&](HANDLE) {
            ++clipboard.unlockCalls;
            std::fill_n(text, count, L'!'); // The capture must already own the unmodified copy.
        };
        ClipboardCaptureService capture(*db, options);
        int accepted = 0;
        const auto result = capture.CaptureCurrent([&] {
            CHECK((clipboard.unlockCalls == 1 && clipboard.closeCalls == 0));
            ++accepted;
            return true;
        });
        CHECK((clipboard.openCalls == 1 && clipboard.closeCalls == 1));
        CHECK((clipboard.lockCalls == 1 && clipboard.unlockCalls == 1));
        CHECK(accepted == static_cast<int>(valid));
        REQUIRE(result.Changed() == valid);
        if (valid) {
            REQUIRE(result.inserted);
            ++inserted;
            const auto saved = history.GetById(result.historyId);
            REQUIRE(saved.has_value());
            CHECK(bool(saved->textContent == expected));
        }
    };
    check(127, 126);
    check(128, 0);
    check(129, 128, true); // The final NUL has only one byte inside the reported extent.
    for (std::size_t lane = 0; lane < 32; ++lane) {
        // Vary the starting alignment and every possible tail length at the page boundary.
        check(128 + lane, 64 + lane);
        check(128 + lane, 127 + lane);
        check(128 + lane, 128 + lane);
    }
    CHECK(history.ListPage(0, 0, L"").totalCount == inserted);
}

TEST_CASE("failed retention changes can be retried without losing the requested trim") {
    using namespace winclipboardx;
    auto db = Database::OpenInMemory();
    ClipboardCaptureService capture(*db);
    HistoryRepository history(*db);
    capture.IngestText(L"older", 1);
    capture.IngestText(L"newer", 2);
    db->Execute("CREATE TRIGGER defer_trim BEFORE DELETE ON history_items "
                "BEGIN SELECT RAISE(ABORT, 'synthetic failure'); END");
    CHECK_THROWS(capture.UpdateCaptureSettings(true, 1));
    CHECK(history.ListPage(0, 0, L"").totalCount == 2);
    db->Execute("DROP TRIGGER defer_trim");
    CHECK(capture.UpdateCaptureSettings(true, 1));
    CHECK(history.ListPage(0, 0, L"").totalCount == 1);
}
