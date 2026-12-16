#include <doctest/doctest.h>
#include "core/ContentFingerprint.h"

#include "app/ClipboardCaptureService.h"
#include "core/PasteService.h"
#include "platform/ClipboardWatcher.h"
#include "storage/Database.h"
#include "storage/HistoryRepository.h"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <optional>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <vector>

namespace {

class ScopedTempDir {
public:
    explicit ScopedTempDir(const std::wstring& leaf)
        : path_(std::filesystem::temp_directory_path() / L"winclipboardx-tests" / leaf) {
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
        std::filesystem::create_directories(path_);
    }

    ~ScopedTempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
    }

    const std::filesystem::path& Path() const {
        return path_;
    }

private:
    std::filesystem::path path_;
};

class ScopedDefaultImageStoreRoot {
public:
    explicit ScopedDefaultImageStoreRoot(const std::wstring& root) {
        winclipboardx::PasteService::SetDefaultImageStoreRoot(root);
    }

    ~ScopedDefaultImageStoreRoot() {
        winclipboardx::PasteService::SetDefaultImageStoreRoot(L"");
    }
};

struct FakePastePlatform {
    struct ClipboardBlock {
        HGLOBAL handle = nullptr;
        std::vector<unsigned char> bytes;
    };

    ClipboardBlock* FindBlock(const HGLOBAL handle) {
        for (auto& block : allocatedBlocks) {
            if (block.handle == handle) {
                return &block;
            }
        }

        return nullptr;
    }

    winclipboardx::PasteService::PlatformHooks MakeHooks() {
        winclipboardx::PasteService::PlatformHooks hooks;
        hooks.clipboardWrite.sequenceNumber = [this] {
            calls.push_back("sequence");
            return sequence;
        };
        hooks.clipboardWrite.openClipboard = [this](HWND ownerWindow) {
            calls.push_back("open");
            ++openClipboardCalls;
            lastOwnerWindow = ownerWindow;
            return openClipboardResult && ownerWindow == this->ownerWindow;
        };
        hooks.clipboardWrite.closeClipboard = [this]() {
            calls.push_back("close");
            ++closeClipboardCalls;
            return closeClipboardResult;
        };
        hooks.clipboardWrite.emptyClipboard = [this]() {
            calls.push_back("empty");
            ++emptyClipboardCalls;
            if (emptyClipboardResult) {
                clipboardText.clear();
            }
            return emptyClipboardResult;
        };
        hooks.clipboardWrite.globalAlloc = [this](UINT flags, SIZE_T bytes) -> HGLOBAL {
            calls.push_back("alloc");
            ++globalAllocCalls;
            lastGlobalAllocFlags = flags;
            lastGlobalAllocBytes = bytes;
            if (failGlobalAlloc) {
                return nullptr;
            }
            const auto handle = reinterpret_cast<HGLOBAL>(
                static_cast<uintptr_t>(reinterpret_cast<uintptr_t>(allocatedHandle) + globalAllocCalls - 1));
            const unsigned char initial = (flags & GMEM_ZEROINIT) ? 0 : 0xCC;
            allocatedBlocks.push_back(ClipboardBlock{handle, std::vector<unsigned char>(bytes, initial)});
            allocatedHandles.push_back(handle);
            return handle;
        };
        hooks.clipboardWrite.globalLock = [this](HGLOBAL handle) -> void* {
            calls.push_back("lock");
            ++globalLockCalls;
            lastLockedHandle = handle;
            auto* block = FindBlock(handle);
            if (block == nullptr || failGlobalLock) {
                return nullptr;
            }

            return block->bytes.data();
        };
        hooks.clipboardWrite.globalUnlock = [this](HGLOBAL handle) {
            calls.push_back("unlock");
            ++globalUnlockCalls;
            lastUnlockedHandle = handle;
            return !failGlobalUnlock;
        };
        hooks.clipboardWrite.setClipboardData = [this](UINT format, HGLOBAL handle) -> HANDLE {
            calls.push_back("set");
            ++setClipboardDataCalls;
            lastClipboardFormat = format;
            lastSetClipboardHandle = handle;
            clipboardFormats.push_back(format);
            clipboardHandles.push_back(handle);
            if (!setClipboardDataResult) {
                return nullptr;
            }
            if (const auto* block = FindBlock(handle); block != nullptr) {
                clipboardBytesByFormat[format] = block->bytes;
                if (format == CF_UNICODETEXT && !block->bytes.empty()) {
                    clipboardText.assign(reinterpret_cast<const wchar_t*>(block->bytes.data()));
                }
            }
            return clipboardHandleResult;
        };
        hooks.clipboardWrite.globalFree = [this](HGLOBAL handle) {
            calls.push_back("free");
            ++globalFreeCalls;
            lastFreedHandle = handle;
            allocatedBlocks.erase(
                std::remove_if(
                    allocatedBlocks.begin(),
                    allocatedBlocks.end(),
                    [handle](const ClipboardBlock& block) { return block.handle == handle; }),
                allocatedBlocks.end());
        };
        hooks.imageClipboard.loadBitmapFromFile = [this](const std::wstring& path) -> HBITMAP {
            ++loadBitmapFromFileCalls;
            loadedImagePaths.push_back(path);
            if (!loadBitmapFromFileResult) {
                return nullptr;
            }

            return loadedBitmapHandle;
        };
        hooks.imageClipboard.deleteBitmap = [this](HBITMAP handle) {
            ++deleteBitmapCalls;
            deletedBitmapHandles.push_back(handle);
        };
        hooks.pasteInput.sendInput = [this](UINT count, const INPUT* inputs, int inputSize) {
            calls.push_back("send");
            ++sendInputCalls;
            lastSendInputCount = count;
            lastSendInputSize = inputSize;
            sentInputs.assign(inputs, inputs + count);
            return sendInputResult;
        };
        return hooks;
    }

    bool openClipboardResult = true;
    DWORD sequence = 10;
    bool closeClipboardResult = true;
    bool emptyClipboardResult = true;
    bool setClipboardDataResult = true;
    bool failGlobalAlloc = false;
    bool failGlobalLock = false;
    bool failGlobalUnlock = false;
    bool loadBitmapFromFileResult = true;
    UINT sendInputResult = 4;
    HWND ownerWindow = reinterpret_cast<HWND>(0x4400);
    HGLOBAL allocatedHandle = reinterpret_cast<HGLOBAL>(0x4401);
    HANDLE clipboardHandleResult = reinterpret_cast<HANDLE>(0x4402);
    HBITMAP loadedBitmapHandle = reinterpret_cast<HBITMAP>(0x4403);

    int openClipboardCalls = 0;
    int closeClipboardCalls = 0;
    int emptyClipboardCalls = 0;
    int globalAllocCalls = 0;
    int globalLockCalls = 0;
    int globalUnlockCalls = 0;
    int setClipboardDataCalls = 0;
    int globalFreeCalls = 0;
    int loadBitmapFromFileCalls = 0;
    int deleteBitmapCalls = 0;
    int sendInputCalls = 0;
    UINT lastGlobalAllocFlags = 0;
    SIZE_T lastGlobalAllocBytes = 0;
    std::optional<HWND> lastOwnerWindow;
    HGLOBAL lastLockedHandle = nullptr;
    HGLOBAL lastUnlockedHandle = nullptr;
    HGLOBAL lastSetClipboardHandle = nullptr;
    HGLOBAL lastFreedHandle = nullptr;
    UINT lastClipboardFormat = 0;
    UINT lastSendInputCount = 0;
    int lastSendInputSize = 0;
    std::vector<std::string_view> calls;
    std::wstring clipboardText;
    std::vector<ClipboardBlock> allocatedBlocks;
    std::vector<HGLOBAL> allocatedHandles;
    std::vector<UINT> clipboardFormats;
    std::vector<HGLOBAL> clipboardHandles;
    std::map<UINT, std::vector<unsigned char>> clipboardBytesByFormat;
    std::vector<std::wstring> loadedImagePaths;
    std::vector<HBITMAP> deletedBitmapHandles;
    std::vector<INPUT> sentInputs;
};

}  // namespace

TEST_CASE("history repository get returns an inserted row by id") {
    auto db = winclipboardx::Database::OpenInMemory();
    winclipboardx::HistoryRepository history(*db);

    const auto id = history.InsertText(L"lookup", L"lookup", false, 123);

    const auto item = history.GetById(id);
    REQUIRE(item.has_value());
    CHECK(item->id == id);
    CHECK(item->textContent == L"lookup");
    CHECK(item->dedupKey == winclipboardx::ContentFingerprint::ForText(item->textContent));
}

TEST_CASE("history repository move-to-top updates ordering after paste") {
    auto db = winclipboardx::Database::OpenInMemory();
    winclipboardx::HistoryRepository history(*db);

    const auto id1 = history.InsertText(L"one", L"one", false, 100);
    const auto id2 = history.InsertText(L"two", L"two", false, 200);

    history.MoveToTop(id1, 300);

    const auto page = history.ListPage(0, 10, L"");
    REQUIRE(page.size() == 2);
    CHECK(page[0].id == id1);
    CHECK(page[0].orderRank == 300);
    CHECK(page[1].id == id2);
}

TEST_CASE("history repository delete removes the row permanently") {
    auto db = winclipboardx::Database::OpenInMemory();
    winclipboardx::HistoryRepository history(*db);

    const auto id = history.InsertText(L"temp", L"temp", false, 100);

    history.DeleteById(id);

    CHECK(history.GetById(id).has_value() == false);
    CHECK(history.ListPage(0, 10, L"").empty());
}

TEST_CASE("paste service custom clipboard writers leave watcher suppression to the injected write path and can move a pasted history item to the top") {
    auto db = winclipboardx::Database::OpenInMemory();
    winclipboardx::HistoryRepository history(*db);
    winclipboardx::ClipboardWatcher watcher;
    std::vector<std::wstring> writtenTexts;
    int pasteInvocations = 0;
    int notifications = 0;

    const auto id1 = history.InsertText(L"one", L"one", false, 100);
    history.InsertText(L"two", L"two", false, 200);

    watcher.Start([&] { ++notifications; });

    winclipboardx::PasteService service(
        history,
        watcher,
        [&writtenTexts](const winclipboardx::HistoryItem& item) {
            writtenTexts.push_back(item.textContent);
            return true;
        },
        [&pasteInvocations]() {
            ++pasteInvocations;
            return true;
        });

    CHECK(service.PasteHistoryItem(id1, true, 300) == true);

    watcher.NotifyClipboardChanged();
    watcher.NotifyClipboardChanged();
    watcher.Stop();

    const auto page = history.ListPage(0, 10, L"");
    REQUIRE(page.size() == 2);
    CHECK(page[0].id == id1);
    CHECK(writtenTexts == std::vector<std::wstring>{L"one"});
    CHECK(pasteInvocations == 1);
    CHECK(notifications == 2);
}

TEST_CASE("paste service returns false for a missing history item without suppressing notifications") {
    auto db = winclipboardx::Database::OpenInMemory();
    winclipboardx::HistoryRepository history(*db);
    winclipboardx::ClipboardWatcher watcher;
    int notifications = 0;
    int writeAttempts = 0;
    int pasteInvocations = 0;

    watcher.Start([&] { ++notifications; });

    winclipboardx::PasteService service(
        history,
        watcher,
        [&writeAttempts](const winclipboardx::HistoryItem&) {
            ++writeAttempts;
            return true;
        },
        [&pasteInvocations]() {
            ++pasteInvocations;
            return true;
        });

    CHECK(service.PasteHistoryItem(999, true, 300) == false);

    watcher.NotifyClipboardChanged();
    watcher.Stop();

    CHECK(writeAttempts == 0);
    CHECK(pasteInvocations == 0);
    CHECK(notifications == 1);
}

TEST_CASE("px1593 text paste prepares Unicode before opening and transfers ownership") {
    auto db = winclipboardx::Database::OpenInMemory();
    winclipboardx::HistoryRepository history(*db);
    winclipboardx::ClipboardWatcher watcher;
    FakePastePlatform platform;
    int notifications = 0;

    const auto pastedText = std::wstring(L"hello ✓");
    const auto id = history.InsertText(pastedText, pastedText, false, 100);
    history.InsertText(L"two", L"two", false, 200);

    watcher.SetSequenceNumberProvider([&platform] { return platform.sequence; });
    watcher.Start([&] { ++notifications; });

    auto hooks = platform.MakeHooks();
    const auto globalUnlock = hooks.clipboardWrite.globalUnlock;
    hooks.clipboardWrite.globalUnlock = [&](HGLOBAL handle) {
        const auto* block = platform.FindBlock(handle);
        REQUIRE(block != nullptr);
        const auto& bytes = block->bytes;
        REQUIRE(bytes.size() == (pastedText.size() + 1) * sizeof(wchar_t));
        REQUIRE(std::memcmp(bytes.data(), pastedText.c_str(), bytes.size()) == 0);
        return globalUnlock(handle);
    };
    winclipboardx::PasteService service(history, watcher, platform.ownerWindow, hooks);

    CHECK(service.PasteHistoryItem(id, true, 300) == true);
    const std::vector<std::string_view> expected{
        "alloc", "lock", "unlock", "open", "empty", "set", "sequence", "close", "send"};
    CHECK(platform.calls == expected);

    watcher.NotifyClipboardChanged();
    watcher.NotifyClipboardChanged();
    CHECK(notifications == 0);
    ++platform.sequence;
    watcher.NotifyClipboardChanged();
    watcher.Stop();

    const auto page = history.ListPage(0, 10, L"");
    REQUIRE(page.size() == 2);
    CHECK(page[0].id == id);

    CHECK(platform.openClipboardCalls == 1);
    REQUIRE(platform.lastOwnerWindow.has_value());
    CHECK(*platform.lastOwnerWindow == platform.ownerWindow);
    CHECK(platform.closeClipboardCalls == 1);
    CHECK(platform.emptyClipboardCalls == 1);
    CHECK(platform.globalAllocCalls == 1);
    CHECK((platform.lastGlobalAllocFlags & GMEM_MOVEABLE) != 0U);
    CHECK(platform.lastGlobalAllocBytes == (pastedText.size() + 1) * sizeof(wchar_t));
    CHECK(platform.globalLockCalls == 1);
    CHECK(platform.lastLockedHandle == platform.allocatedHandle);
    CHECK(platform.globalUnlockCalls == 1);
    CHECK(platform.lastUnlockedHandle == platform.allocatedHandle);
    CHECK(platform.setClipboardDataCalls == 1);
    CHECK(platform.lastClipboardFormat == CF_UNICODETEXT);
    CHECK(platform.lastSetClipboardHandle == platform.allocatedHandle);
    CHECK(platform.clipboardText == pastedText);
    CHECK(platform.globalFreeCalls == 0);
    CHECK(platform.sendInputCalls == 1);
    CHECK(platform.lastSendInputCount == 4);
    CHECK(platform.lastSendInputSize == sizeof(INPUT));
    REQUIRE(platform.sentInputs.size() == 4);
    CHECK(platform.sentInputs[0].type == INPUT_KEYBOARD);
    CHECK(platform.sentInputs[0].ki.wVk == VK_CONTROL);
    CHECK(platform.sentInputs[0].ki.dwFlags == 0);
    CHECK(platform.sentInputs[1].type == INPUT_KEYBOARD);
    CHECK(platform.sentInputs[1].ki.wVk == static_cast<WORD>('V'));
    CHECK(platform.sentInputs[1].ki.dwFlags == 0);
    CHECK(platform.sentInputs[2].type == INPUT_KEYBOARD);
    CHECK(platform.sentInputs[2].ki.wVk == static_cast<WORD>('V'));
    CHECK(platform.sentInputs[2].ki.dwFlags == KEYEVENTF_KEYUP);
    CHECK(platform.sentInputs[3].type == INPUT_KEYBOARD);
    CHECK(platform.sentInputs[3].ki.wVk == VK_CONTROL);
    CHECK(platform.sentInputs[3].ki.dwFlags == KEYEVENTF_KEYUP);
    CHECK(notifications == 1);
}

TEST_CASE("px1593 text paste preserves the prior clipboard on preparation and open failures") {
    auto db = winclipboardx::Database::OpenInMemory();
    winclipboardx::HistoryRepository history(*db);
    winclipboardx::ClipboardWatcher watcher;
    FakePastePlatform platform;
    platform.clipboardText = L"previous text";
    const auto id = history.InsertText(L"new text", L"new text", false, 100);
    std::vector<std::string_view> expected;

    SUBCASE("allocation fails") {
        platform.failGlobalAlloc = true;
        expected = {"alloc"};
    }
    SUBCASE("locking fails") {
        platform.failGlobalLock = true;
        expected = {"alloc", "lock", "free"};
    }
    SUBCASE("unlocking fails") {
        platform.failGlobalUnlock = true;
        expected = {"alloc", "lock", "unlock", "free"};
    }
    SUBCASE("opening fails") {
        platform.openClipboardResult = false;
        expected = {"alloc", "lock", "unlock", "open", "free"};
    }
    SUBCASE("emptying fails") {
        platform.emptyClipboardResult = false;
        expected = {"alloc", "lock", "unlock", "open", "empty", "close", "free"};
    }

    winclipboardx::PasteService service(history, watcher, platform.ownerWindow, platform.MakeHooks());
    CHECK_FALSE(service.PasteHistoryItem(id, true, 300));
    CHECK(platform.calls == expected);
    CHECK(platform.clipboardText == L"previous text");
    CHECK(platform.allocatedBlocks.empty());
    const auto item = history.GetById(id);
    REQUIRE(item.has_value());
    CHECK(item->pasteCount == 0);
    CHECK(item->orderRank == 100);
}

TEST_CASE("px1593 text publish failure frees the block without sending paste or suppressing notifications") {
    auto db = winclipboardx::Database::OpenInMemory();
    winclipboardx::HistoryRepository history(*db);
    winclipboardx::ClipboardWatcher watcher;
    FakePastePlatform platform;
    platform.clipboardText = L"previous text";
    platform.setClipboardDataResult = false;
    int notifications = 0;

    const auto id = history.InsertText(L"hello", L"hello", false, 100);

    watcher.SetSequenceNumberProvider([&platform] { return platform.sequence; });
    watcher.Start([&] { ++notifications; });

    winclipboardx::PasteService service(history, watcher, platform.ownerWindow, platform.MakeHooks());

    CHECK(service.PasteHistoryItem(id, true, 300) == false);
    const std::vector<std::string_view> expected{
        "alloc", "lock", "unlock", "open", "empty", "set", "close", "free"};
    CHECK(platform.calls == expected);
    CHECK(platform.clipboardText.empty());

    watcher.NotifyClipboardChanged();
    watcher.NotifyClipboardChanged();
    CHECK(notifications == 2);
    ++platform.sequence;
    watcher.NotifyClipboardChanged();
    watcher.Stop();

    const auto item = history.GetById(id);
    REQUIRE(item.has_value());
    CHECK(item->orderRank == 100);
    CHECK(platform.openClipboardCalls == 1);
    CHECK(platform.closeClipboardCalls == 1);
    CHECK(platform.emptyClipboardCalls == 1);
    CHECK(platform.globalAllocCalls == 1);
    CHECK(platform.globalLockCalls == 1);
    CHECK(platform.globalUnlockCalls == 1);
    CHECK(platform.setClipboardDataCalls == 1);
    CHECK(platform.globalFreeCalls == 1);
    CHECK(platform.lastFreedHandle == platform.allocatedHandle);
    CHECK(platform.sendInputCalls == 0);
    CHECK(notifications == 3);
}

TEST_CASE("paste service returns false for image history items without a real image clipboard path or watcher suppression") {
    auto db = winclipboardx::Database::OpenInMemory();
    winclipboardx::HistoryRepository history(*db);
    winclipboardx::ClipboardWatcher watcher;
    FakePastePlatform platform;
    platform.loadBitmapFromFileResult = false;
    int notifications = 0;

    const auto id = history.InsertImage(L"images/cat.png", L"images/cat-thumb.png", L"image:images/cat.png", false, 100);

    watcher.SetSequenceNumberProvider([&platform] { return platform.sequence; });
    watcher.Start([&] { ++notifications; });

    winclipboardx::PasteService service(history, watcher, platform.ownerWindow, platform.MakeHooks());

    CHECK(service.PasteHistoryItem(id, true, 300) == false);

    watcher.NotifyClipboardChanged();
    watcher.Stop();

    const auto item = history.GetById(id);
    REQUIRE(item.has_value());
    CHECK(item->orderRank == 100);
    CHECK(platform.loadBitmapFromFileCalls == 1);
    CHECK(platform.openClipboardCalls == 0);
    CHECK(platform.emptyClipboardCalls == 0);
    CHECK(platform.globalAllocCalls == 0);
    CHECK(platform.setClipboardDataCalls == 0);
    CHECK(platform.sendInputCalls == 0);
    CHECK(notifications == 1);
}

TEST_CASE("px1593 image paste prepares available formats before opening with its owner") {
    ScopedTempDir tempDir(L"paste-images-default");
    ScopedDefaultImageStoreRoot storeRoot(tempDir.Path().wstring());
    auto db = winclipboardx::Database::OpenInMemory();
    winclipboardx::HistoryRepository history(*db);
    winclipboardx::ClipboardWatcher watcher;
    FakePastePlatform platform;
    int notifications = 0;

    const auto relativeImagePath = (std::filesystem::path(L"images") / L"original" / L"cat.png").wstring();
    const auto absoluteImagePath = tempDir.Path() / relativeImagePath;
    std::filesystem::create_directories(absoluteImagePath.parent_path());
    const std::vector<unsigned char> pngBytes{
        0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A, 0x00, 0x00, 0x00, 0x0D, 0x49, 0x48, 0x44, 0x52,
        0x00, 0x00, 0x00, 0x20, 0x00, 0x00, 0x00, 0x20, 0x08, 0x06, 0x00, 0x00, 0x00, 0x73, 0x7A, 0x7A,
        0xF4, 0x00, 0x00, 0x00, 0x01, 0x73, 0x52, 0x47, 0x42, 0x00, 0xAE, 0xCE, 0x1C, 0xE9, 0x00, 0x00,
        0x00, 0x04, 0x67, 0x41, 0x4D, 0x41, 0x00, 0x00, 0xB1, 0x8F, 0x0B, 0xFC, 0x61, 0x05, 0x00, 0x00,
        0x00, 0x09, 0x70, 0x48, 0x59, 0x73, 0x00, 0x00, 0x0E, 0xC3, 0x00, 0x00, 0x0E, 0xC3, 0x01, 0xC7,
        0x6F, 0xA8, 0x64, 0x00, 0x00, 0x00, 0x2C, 0x49, 0x44, 0x41, 0x54, 0x58, 0x47, 0xED, 0xCE, 0x21,
        0x01, 0x00, 0x00, 0x0C, 0x04, 0xA1, 0xEB, 0x5F, 0xFA, 0x17, 0x63, 0x06, 0x81, 0xA7, 0xD5, 0x3E,
        0x09, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x3C,
        0x07, 0xDA, 0x01, 0x54, 0x0D, 0xF8, 0x6A, 0x90, 0x4D, 0xDC, 0x0A, 0x00, 0x00, 0x00, 0x00, 0x49,
        0x45, 0x4E, 0x44, 0xAE, 0x42, 0x60, 0x82,
    };
    std::ofstream stream(absoluteImagePath, std::ios::binary | std::ios::trunc);
    stream.write(reinterpret_cast<const char*>(pngBytes.data()), static_cast<std::streamsize>(pngBytes.size()));
    stream.close();

    const auto id = history.InsertImage(relativeImagePath, L"", L"image:cat", false, 100);

    watcher.SetSequenceNumberProvider([&platform] { return platform.sequence; });
    watcher.Start([&] { ++notifications; });

    auto hooks = platform.MakeHooks();
    hooks.imageClipboard.loadBitmapFromFile = {};
    hooks.imageClipboard.deleteBitmap = [&](HBITMAP handle) {
        ++platform.deleteBitmapCalls;
        CHECK(::DeleteObject(handle) != FALSE);
    };
    bool prepared = true;
    SUBCASE("transfer all prepared formats") {}
    SUBCASE("the final format cannot be unlocked") {
        prepared = false;
        const auto unlock = hooks.clipboardWrite.globalUnlock;
        hooks.clipboardWrite.globalUnlock = [&, unlock](HGLOBAL handle) {
            return unlock(handle) && platform.globalUnlockCalls < 4;
        };
    }
    SUBCASE("the system rejects every publication") { platform.setClipboardDataResult = false; }
    platform.clipboardText = L"previous text";
    winclipboardx::PasteService service(history, watcher, platform.ownerWindow, hooks);
    CHECK(service.PasteHistoryItem(id, true, 300) == (prepared && platform.setClipboardDataResult));
    CHECK(platform.globalUnlockCalls == 4);
    if (!prepared || !platform.setClipboardDataResult) {
        CHECK(platform.openClipboardCalls == (prepared ? 1 : 0));
        CHECK(platform.emptyClipboardCalls == (prepared ? 1 : 0));
        CHECK(platform.clipboardText == (prepared ? L"" : L"previous text"));
        CHECK(platform.globalFreeCalls == 4);
        CHECK(platform.allocatedBlocks.empty());
        CHECK(platform.deleteBitmapCalls == 1);
        CHECK(platform.sendInputCalls == 0);
        watcher.Stop();
        return;
    }
    CHECK(platform.deleteBitmapCalls == 0);
    CHECK(platform.globalFreeCalls == 0);
    const auto opened = std::find(platform.calls.begin(), platform.calls.end(), "open");
    CHECK(std::count(platform.calls.begin(), opened, "unlock") == 4);

    for (int index = 0; index < 8; ++index) {
        watcher.NotifyClipboardChanged();
    }
    CHECK(notifications == 0);
    ++platform.sequence;
    watcher.NotifyClipboardChanged();
    watcher.Stop();

    const auto page = history.ListPage(0, 10, L"");
    REQUIRE(page.size() == 1);
    CHECK(page[0].id == id);
    CHECK(page[0].orderRank == 300);

    CHECK(platform.openClipboardCalls == 1);
    REQUIRE(platform.lastOwnerWindow.has_value());
    CHECK(*platform.lastOwnerWindow == platform.ownerWindow);
    CHECK(platform.closeClipboardCalls == 1);
    CHECK(platform.emptyClipboardCalls == 1);
    CHECK(platform.setClipboardDataCalls >= 3);
    CHECK(std::find(platform.clipboardFormats.begin(), platform.clipboardFormats.end(), CF_HDROP) !=
          platform.clipboardFormats.end());
    CHECK(std::find(platform.clipboardFormats.begin(), platform.clipboardFormats.end(), CF_DIB) !=
          platform.clipboardFormats.end());
    const auto bitmap = std::find(platform.clipboardFormats.begin(), platform.clipboardFormats.end(), CF_BITMAP);
    REQUIRE(bitmap != platform.clipboardFormats.end());
    // The fake clipboard, not PasteService, now owns this real GDI bitmap.
    CHECK(::DeleteObject(platform.clipboardHandles[bitmap - platform.clipboardFormats.begin()]) != FALSE);
    const auto pngFormat = ::RegisterClipboardFormatW(L"PNG");
    REQUIRE(pngFormat != 0);
    CHECK(std::find(platform.clipboardFormats.begin(), platform.clipboardFormats.end(), pngFormat) !=
          platform.clipboardFormats.end());
    REQUIRE(platform.clipboardBytesByFormat.count(pngFormat) == 1);
    CHECK(platform.clipboardBytesByFormat.at(pngFormat) == pngBytes);
    const auto preferredDropEffectFormat = ::RegisterClipboardFormatW(L"Preferred DropEffect");
    REQUIRE(preferredDropEffectFormat != 0);
    const std::vector<UINT> order{CF_HDROP, preferredDropEffectFormat, CF_DIB, pngFormat, CF_BITMAP};
    CHECK(platform.clipboardFormats == order);
    CHECK(platform.sendInputCalls == 1);
    CHECK(notifications == 1);
}

TEST_CASE("image paste reads PNG into movable memory and discards incomplete reads before opening") {
    using namespace winclipboardx;
    ScopedTempDir tempDir(L"paste-png-direct");
    const auto path = tempDir.Path() / L"image.png";
    const auto png = ::RegisterClipboardFormatW(L"PNG");
    const auto effect = ::RegisterClipboardFormatW(L"Preferred DropEffect");
    REQUIRE((png && effect));
    enum class Case { Complete, Missing, Empty, Short, Alloc, Lock, Unlock, ShortUnlock, Open, Reject };
    auto test = Case::Complete;
    SUBCASE("complete binary payload") {}
    SUBCASE("missing file") { test = Case::Missing; }
    SUBCASE("empty file") { test = Case::Empty; }
    SUBCASE("file shrinks after sizing") { test = Case::Short; }
    SUBCASE("PNG allocation fails") { test = Case::Alloc; }
    SUBCASE("PNG lock fails") { test = Case::Lock; }
    SUBCASE("PNG unlock fails") { test = Case::Unlock; }
    SUBCASE("unlock fails after a short read") { test = Case::ShortUnlock; }
    SUBCASE("clipboard remains busy") { test = Case::Open; }
    SUBCASE("only PNG publication fails") { test = Case::Reject; }

    std::vector<unsigned char> payload(256 * 1024 + 19);
    for (size_t i = 0; i < payload.size(); ++i) payload[i] = static_cast<unsigned char>(i * 157 + i / 251);
    if (test != Case::Missing) {
        std::ofstream file(path, std::ios::binary);
        if (test != Case::Empty)
            file.write(reinterpret_cast<const char*>(payload.data()), static_cast<std::streamsize>(payload.size()));
        file.close();
        REQUIRE(file.good());
    }
    auto db = Database::OpenInMemory();
    HistoryRepository history(*db);
    ClipboardWatcher watcher;
    FakePastePlatform platform;
    platform.loadedBitmapHandle = reinterpret_cast<HBITMAP>(INVALID_HANDLE_VALUE); // Skip optional GDI conversion.
    platform.clipboardText = L"previous";
    platform.openClipboardResult = test != Case::Open;
    auto hooks = platform.MakeHooks();
    HGLOBAL block = nullptr;
    bool attempted = false;
    hooks.clipboardWrite.globalAlloc = [&, alloc = hooks.clipboardWrite.globalAlloc](UINT flags, SIZE_T bytes) {
        if (bytes != payload.size()) return alloc(flags, bytes);
        CHECK_FALSE(attempted);
        attempted = true;
        CHECK((flags & GMEM_MOVEABLE) != 0);
        if (test == Case::Short || test == Case::ShortUnlock) {
            // Keep sharing with the still-open reader and leave a genuine partial payload.
            const auto writer = ::CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                              nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            REQUIRE(writer != INVALID_HANDLE_VALUE);
            const bool shortened = ::SetFilePointer(writer, 17, nullptr, FILE_BEGIN) == 17 && ::SetEndOfFile(writer);
            ::CloseHandle(writer);
            REQUIRE(shortened);
        }
        platform.failGlobalAlloc = test == Case::Alloc;
        platform.failGlobalLock = test == Case::Lock;
        platform.failGlobalUnlock = test == Case::Unlock || test == Case::ShortUnlock;
        block = alloc(flags, bytes);
        return block;
    };
    hooks.clipboardWrite.setClipboardData = [&, set = hooks.clipboardWrite.setClipboardData](UINT format, HGLOBAL h) {
        platform.setClipboardDataResult = !(test == Case::Reject && format == png);
        return set(format, h);
    };
    FavoriteItem item;
    item.kind = ItemKind::Image;
    item.imageRelPath = path.wstring();
    PasteService service(history, watcher, platform.ownerWindow, hooks);
    const bool prepared = test != Case::Alloc && test != Case::Lock && test != Case::Unlock && test != Case::ShortUnlock;
    const bool pasted = prepared && test != Case::Open;
    CHECK(service.PasteFavoriteItem(item) == pasted);
    CHECK(attempted == (test != Case::Missing && test != Case::Empty));
    CHECK(platform.openClipboardCalls == (prepared ? 1 : 0));
    CHECK(platform.emptyClipboardCalls == (pasted ? 1 : 0));
    CHECK(platform.closeClipboardCalls == (pasted ? 1 : 0));
    CHECK(platform.sendInputCalls == (pasted ? 1 : 0));
    CHECK(platform.deleteBitmapCalls == (pasted ? 0 : 1));
    if (!pasted) {
        CHECK(platform.clipboardText == L"previous");
        CHECK(platform.clipboardFormats.empty());
        CHECK(platform.allocatedBlocks.empty());
        CHECK(platform.globalFreeCalls == static_cast<int>(platform.allocatedHandles.size()));
        if (test == Case::ShortUnlock) CHECK(platform.lastUnlockedHandle == block);
        return;
    }
    const bool publish = test == Case::Complete || test == Case::Reject;
    std::vector<UINT> order{CF_HDROP, effect};
    if (publish) order.push_back(png);
    order.push_back(CF_BITMAP);
    REQUIRE(platform.clipboardFormats == order);
    if (publish) CHECK(platform.clipboardHandles[2] == block);
    if (test == Case::Complete) {
        REQUIRE(platform.clipboardBytesByFormat.count(png) == 1);
        CHECK(bool(platform.clipboardBytesByFormat.at(png) == payload));
        CHECK(platform.FindBlock(block) != nullptr);
        CHECK(platform.globalFreeCalls == 0);
    } else {
        CHECK(platform.clipboardBytesByFormat.count(png) == 0);
        CHECK(platform.FindBlock(block) == nullptr);
        CHECK(platform.globalFreeCalls == (block ? 1 : 0));
        if (test == Case::Short) {
            CHECK(platform.lastUnlockedHandle == block);
            CHECK(std::find(platform.calls.begin(), platform.calls.end(), "free") <
                  std::find(platform.calls.begin(), platform.calls.end(), "open"));
        }
    }
}

TEST_CASE("image paste CF_DIB publishes bottom-up pixels and distinguishes conversion from memory failures") {
    ScopedTempDir tempDir(L"paste-synthetic-dib");
    auto db = winclipboardx::Database::OpenInMemory();
    winclipboardx::HistoryRepository history(*db);
    winclipboardx::ClipboardWatcher watcher;
    FakePastePlatform platform;
    const auto id = history.InsertImage((tempDir.Path() / L"missing.png").wstring(), L"", L"image:dib", false, 100);

    BITMAPINFO source{};
    source.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    source.bmiHeader.biWidth = 2;
    source.bmiHeader.biHeight = -2;  // Top-down source; published CF_DIB is bottom-up.
    source.bmiHeader.biPlanes = 1;
    source.bmiHeader.biBitCount = 32;
    source.bmiHeader.biCompression = BI_RGB;
    void* pixels = nullptr;
    std::unique_ptr<std::remove_pointer_t<HBITMAP>, decltype(&::DeleteObject)> bitmap(
        ::CreateDIBSection(nullptr, &source, DIB_RGB_COLORS, &pixels, nullptr, 0), &::DeleteObject);
    REQUIRE(bitmap.get() != nullptr);
    REQUIRE(pixels != nullptr);
    const DWORD topDown[] = {0x00112233, 0x00445566, 0x00778899, 0x00AABBCC};
    std::memcpy(pixels, topDown, sizeof(topDown));
    platform.loadedBitmapHandle = bitmap.get();
    platform.clipboardText = L"previous text";

    enum class Failure { None, Alloc, Lock, Unlock, Convert } failure = Failure::None;
    SUBCASE("complete conversion") {}
    SUBCASE("DIB allocation fails") { failure = Failure::Alloc; }
    SUBCASE("DIB lock fails") { failure = Failure::Lock; }
    SUBCASE("DIB unlock fails") { failure = Failure::Unlock; }
    SUBCASE("GetDIBits fails after sizing the bitmap") { failure = Failure::Convert; }

    constexpr auto dibSize = sizeof(BITMAPINFOHEADER) + sizeof(topDown);
    auto hooks = platform.MakeHooks();
    bool attemptedDib = false;
    HGLOBAL dibHandle = nullptr;
    hooks.clipboardWrite.globalAlloc = [&, alloc = hooks.clipboardWrite.globalAlloc](UINT flags, SIZE_T bytes) {
        if (bytes != dibSize) return alloc(flags, bytes);
        attemptedDib = true;
        CHECK((flags & GMEM_MOVEABLE) != 0);
        CHECK((flags & GMEM_ZEROINIT) != 0);
        platform.failGlobalAlloc = failure == Failure::Alloc;
        platform.failGlobalLock = failure == Failure::Lock;
        platform.failGlobalUnlock = failure == Failure::Unlock;
        if (failure == Failure::Convert) bitmap.reset();  // GetObject already succeeded; GetDIBits must fail.
        dibHandle = alloc(flags, bytes);
        return dibHandle;
    };
    // Reject CF_BITMAP so the fake clipboard never assumes ownership of our test GDI object.
    hooks.clipboardWrite.setClipboardData = [set = hooks.clipboardWrite.setClipboardData](UINT format, HGLOBAL handle) {
        return format == CF_BITMAP ? nullptr : set(format, handle);
    };
    winclipboardx::PasteService service(history, watcher, platform.ownerWindow, hooks);
    const bool canPaste = failure == Failure::None || failure == Failure::Convert;
    CHECK(service.PasteHistoryItem(id, false, 200) == canPaste);
    REQUIRE(attemptedDib);
    CHECK(platform.deleteBitmapCalls == 1);
    CHECK(platform.sendInputCalls == (canPaste ? 1 : 0));
    if (!canPaste) {
        CHECK(platform.openClipboardCalls == 0);
        CHECK(platform.emptyClipboardCalls == 0);
        CHECK(platform.setClipboardDataCalls == 0);
        CHECK(platform.clipboardText == L"previous text");
        CHECK(platform.allocatedBlocks.empty());
        return;
    }
    CHECK(platform.clipboardBytesByFormat.count(CF_HDROP) == 1);
    if (failure == Failure::Convert) {
        CHECK(std::find(platform.clipboardFormats.begin(), platform.clipboardFormats.end(), CF_DIB) ==
              platform.clipboardFormats.end());
        CHECK(platform.FindBlock(dibHandle) == nullptr);
        return;
    }
    REQUIRE(platform.clipboardBytesByFormat.count(CF_DIB) == 1);
    const auto& bytes = platform.clipboardBytesByFormat.at(CF_DIB);
    REQUIRE(bytes.size() == dibSize);
    BITMAPINFOHEADER header{};
    std::memcpy(&header, bytes.data(), sizeof(header));
    CHECK(header.biSize == sizeof(header));
    CHECK(header.biWidth == 2);
    CHECK(header.biHeight == 2);
    CHECK(header.biPlanes == 1);
    CHECK(header.biBitCount == 32);
    CHECK(header.biCompression == BI_RGB);
    CHECK(header.biSizeImage == sizeof(topDown));
    const DWORD bottomUp[] = {topDown[2], topDown[3], topDown[0], topDown[1]};
    for (size_t i = 0; i < 4; ++i) {
        DWORD pixel = 0;
        std::memcpy(&pixel, bytes.data() + sizeof(header) + i * sizeof(pixel), sizeof(pixel));
        CHECK((pixel & 0x00FFFFFF) == bottomUp[i]);  // BI_RGB does not specify the high byte.
    }
}

TEST_CASE("paste service suppresses internal image recapture bursts so the original history id stays stable") {
    ScopedTempDir tempDir(L"paste-image-suppression");
    ScopedDefaultImageStoreRoot storeRoot(tempDir.Path().wstring());
    auto db = winclipboardx::Database::OpenInMemory();
    winclipboardx::HistoryRepository history(*db);
    winclipboardx::ClipboardWatcher watcher;
    FakePastePlatform platform;
    int captures = 0;

    const auto id = history.InsertImage(L"images\\original\\same.png", L"images\\thumbs\\same.png", L"image:same", false, 100);

    winclipboardx::ClipboardCaptureOptions captureOptions;
    captureOptions.readText = []() { return std::optional<std::wstring>{}; };
    captureOptions.readImage = []() -> std::optional<winclipboardx::ClipboardImageContent> {
        return winclipboardx::ClipboardImageContent{
            L"images\\original\\same.png",
            L"images\\thumbs\\same.png",
            L"image:same",
        };
    };
    captureOptions.now = []() { return 444LL; };
    winclipboardx::ClipboardCaptureService capture(*db, captureOptions);

    watcher.SetSequenceNumberProvider([&platform] { return platform.sequence; });
    watcher.Start([&] {
        ++captures;
        (void)capture.CaptureCurrent();
    });

    winclipboardx::PasteService service(history, watcher, platform.ownerWindow, platform.MakeHooks());

    CHECK(service.PasteHistoryItem(id, true, 300) == true);

    watcher.NotifyClipboardChanged();
    watcher.NotifyClipboardChanged();
    watcher.NotifyClipboardChanged();
    watcher.NotifyClipboardChanged();
    watcher.NotifyClipboardChanged();
    watcher.NotifyClipboardChanged();
    watcher.Stop();

    const auto page = history.ListPage(0, 10, L"");
    REQUIRE(page.size() == 1);
    CHECK(page[0].id == id);
    CHECK(page[0].dedupKey == L"image:same");
    CHECK(page[0].orderRank == 300);
    CHECK(captures == 0);
}

TEST_CASE("paste service immediately captures a new external copy after a native text or image paste") {
    ScopedTempDir tempDir(L"paste-immediate-external-copy");
    ScopedDefaultImageStoreRoot storeRoot(tempDir.Path().wstring());
    auto db = winclipboardx::Database::OpenInMemory();
    winclipboardx::HistoryRepository history(*db);
    winclipboardx::ClipboardWatcher watcher;
    FakePastePlatform platform;
    long long pastedId = 0;
    SUBCASE("text paste") {
        pastedId = history.InsertText(L"Original text", L"Original text", false, 100);
    }
    SUBCASE("image paste") {
        pastedId = history.InsertImage(L"images\\original\\same.png", L"", L"image:same", false, 100);
    }

    winclipboardx::ClipboardCaptureOptions captureOptions;
    captureOptions.readText = [&platform] { return std::optional<std::wstring>(platform.clipboardText); };
    captureOptions.ignoreTextDedupKey = [&watcher](const std::wstring& key) {
        return watcher.ConsumeIgnoredTextCapture(key);
    };
    captureOptions.now = [] { return 400LL; };
    winclipboardx::ClipboardCaptureService capture(*db, captureOptions);
    int captures = 0;
    watcher.SetSequenceNumberProvider([&platform] { return platform.sequence; });
    watcher.SetTickCountProvider([] { return 100ULL; });
    watcher.Start([&] {
        ++captures;
        (void)capture.CaptureCurrentText();
    });
    winclipboardx::PasteService service(history, watcher, platform.ownerWindow, platform.MakeHooks());

    REQUIRE(service.PasteHistoryItem(pastedId, true, 300));
    watcher.NotifyClipboardChanged();
    CHECK(captures == 0);

    ++platform.sequence;
    platform.clipboardText = L"A different external copy";
    watcher.NotifyClipboardChanged();

    CHECK(captures == 1);
    const auto rows = history.ListPage(0, 10, L"");
    REQUIRE(rows.size() == 2);
    CHECK(rows.front().textContent == L"A different external copy");
    CHECK(history.GetById(pastedId).has_value());
}

TEST_CASE("paste service ignores a later text recapture with the same dedup key") {
    auto db = winclipboardx::Database::OpenInMemory();
    winclipboardx::HistoryRepository history(*db);
    winclipboardx::ClipboardWatcher watcher;
    int captures = 0;

    const auto id = history.InsertText(L"alpha", L"alpha", false, 100);

    winclipboardx::ClipboardCaptureOptions captureOptions;
    captureOptions.readText = []() { return std::optional<std::wstring>(L"alpha"); };
    captureOptions.ignoreTextDedupKey = [&watcher](const std::wstring& dedupKey) {
        return watcher.ConsumeIgnoredTextCapture(dedupKey);
    };
    captureOptions.now = []() { return 444LL; };
    winclipboardx::ClipboardCaptureService capture(*db, captureOptions);

    std::uint64_t now = 100;
    watcher.SetTickCountProvider([&now] { return now; });
    watcher.Start([&] {
        ++captures;
        (void)capture.CaptureCurrent();
    });

    winclipboardx::PasteService service(
        history,
        watcher,
        [](const winclipboardx::HistoryItem&) { return true; },
        [] { return true; });

    CHECK(service.PasteHistoryItem(id, true, 300) == true);

    now = 1000;
    watcher.NotifyClipboardChanged();
    watcher.Stop();

    const auto page = history.ListPage(0, 10, L"");
    REQUIRE(page.size() == 1);
    CHECK(page[0].id == id);
    CHECK(page[0].textContent == L"alpha");
    CHECK(page[0].dedupKey == winclipboardx::ContentFingerprint::ForText(page[0].textContent));
    CHECK(page[0].orderRank == 300);
    CHECK(captures == 1);
}

TEST_CASE("paste service ignores a later image recapture with the same dedup key") {
    auto db = winclipboardx::Database::OpenInMemory();
    winclipboardx::HistoryRepository history(*db);
    winclipboardx::ClipboardWatcher watcher;
    int captures = 0;

    const auto id = history.InsertImage(L"images\\original\\same.png", L"images\\thumbs\\same.png", L"image:same", false, 100);

    winclipboardx::ClipboardCaptureOptions captureOptions;
    captureOptions.readText = []() { return std::optional<std::wstring>{}; };
    captureOptions.readImage = []() -> std::optional<winclipboardx::ClipboardImageContent> {
        return winclipboardx::ClipboardImageContent{
            L"images\\original\\same.png",
            L"images\\thumbs\\same.png",
            L"image:same",
        };
    };
    captureOptions.ignoreImageDedupKey = [&watcher](const std::wstring& dedupKey) {
        return watcher.ConsumeIgnoredImageCapture(dedupKey);
    };
    captureOptions.now = []() { return 555LL; };
    winclipboardx::ClipboardCaptureService capture(*db, captureOptions);

    std::uint64_t now = 100;
    watcher.SetTickCountProvider([&now] { return now; });
    watcher.Start([&] {
        ++captures;
        (void)capture.CaptureCurrent();
    });

    winclipboardx::PasteService service(
        history,
        watcher,
        [](const winclipboardx::HistoryItem&) { return true; },
        [] { return true; });

    CHECK(service.PasteHistoryItem(id, true, 300) == true);

    now = 2000;
    watcher.NotifyClipboardChanged();
    watcher.Stop();

    const auto page = history.ListPage(0, 10, L"");
    REQUIRE(page.size() == 1);
    CHECK(page[0].id == id);
    CHECK(page[0].dedupKey == L"image:same");
    CHECK(page[0].orderRank == 300);
    CHECK(captures == 1);
}
