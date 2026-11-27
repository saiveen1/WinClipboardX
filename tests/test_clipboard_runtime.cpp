#include <doctest/doctest.h>

#include "platform/ClipboardWatcher.h"
#include "storage/StorageWorker.h"
#include "storage/ThumbnailWorker.h"

#include <chrono>
#include <condition_variable>
#include <mutex>
#include <stdexcept>
#include <vector>

using namespace std::chrono_literals;

TEST_CASE("clipboard watcher routes WM_CLIPBOARDUPDATE through a registered message window") {
    winclipboardx::ClipboardWatcher watcher;
    int notifications = 0;

    const auto messageWindow = reinterpret_cast<HWND>(0x1010);
    const auto otherWindow = reinterpret_cast<HWND>(0x2020);

    watcher.StartMessageWindow(messageWindow, [&] { ++notifications; });

    CHECK(watcher.IsRunning() == true);
    CHECK(watcher.UsesMessageWindow() == true);
    CHECK(watcher.MessageWindow() == messageWindow);
    CHECK(watcher.ClipboardUpdateMessage() == WM_CLIPBOARDUPDATE);

    CHECK(watcher.RouteWindowMessage(otherWindow, WM_CLIPBOARDUPDATE) == false);
    CHECK(watcher.RouteWindowMessage(messageWindow, WM_APP + 1) == false);
    CHECK(watcher.RouteWindowMessage(messageWindow, WM_CLIPBOARDUPDATE) == true);
    CHECK(notifications == 1);
}

TEST_CASE("clipboard watcher clears suppression and message routing when restarted") {
    winclipboardx::ClipboardWatcher watcher;
    int notifications = 0;

    const auto messageWindow = reinterpret_cast<HWND>(0x3030);

    watcher.StartMessageWindow(messageWindow, [&] { ++notifications; });
    watcher.SuppressForInternalPaste();

    CHECK(watcher.PendingSuppressedNotifications() == 1);
    CHECK(watcher.RouteWindowMessage(messageWindow, WM_CLIPBOARDUPDATE) == true);
    CHECK(notifications == 0);
    CHECK(watcher.PendingSuppressedNotifications() == 0);

    watcher.Stop();

    watcher.Start([&] { ++notifications; });

    CHECK(watcher.UsesMessageWindow() == false);
    CHECK(watcher.MessageWindow() == nullptr);
    CHECK(watcher.PendingSuppressedNotifications() == 0);
    CHECK(watcher.RouteWindowMessage(messageWindow, WM_CLIPBOARDUPDATE) == false);

    watcher.NotifyClipboardChanged();
    CHECK(notifications == 1);
}

TEST_CASE("clipboard watcher suppresses an internal paste burst for the configured time window") {
    winclipboardx::ClipboardWatcher watcher;
    int notifications = 0;
    std::uint64_t now = 100;

    const auto messageWindow = reinterpret_cast<HWND>(0x4040);
    watcher.SetTickCountProvider([&now] { return now; });
    watcher.StartMessageWindow(messageWindow, [&] { ++notifications; });
    watcher.SuppressForInternalPasteBurst(2, 500);

    CHECK(watcher.RouteWindowMessage(messageWindow, WM_CLIPBOARDUPDATE) == true);
    CHECK(watcher.RouteWindowMessage(messageWindow, WM_CLIPBOARDUPDATE) == true);
    CHECK(watcher.RouteWindowMessage(messageWindow, WM_CLIPBOARDUPDATE) == true);
    CHECK(watcher.RouteWindowMessage(messageWindow, WM_CLIPBOARDUPDATE) == true);
    CHECK(notifications == 0);

    now = 700;
    CHECK(watcher.RouteWindowMessage(messageWindow, WM_CLIPBOARDUPDATE) == true);
    CHECK(notifications == 1);
}

TEST_CASE("clipboard watcher clears leftover suppressed notifications after the burst window expires") {
    winclipboardx::ClipboardWatcher watcher;
    int notifications = 0;
    std::uint64_t now = 100;

    const auto messageWindow = reinterpret_cast<HWND>(0x5050);
    watcher.SetTickCountProvider([&now] { return now; });
    watcher.StartMessageWindow(messageWindow, [&] { ++notifications; });
    watcher.SuppressForInternalPasteBurst(8, 500);

    CHECK(watcher.RouteWindowMessage(messageWindow, WM_CLIPBOARDUPDATE) == true);
    CHECK(watcher.RouteWindowMessage(messageWindow, WM_CLIPBOARDUPDATE) == true);
    CHECK(notifications == 0);
    CHECK(watcher.PendingSuppressedNotifications() == 6);

    now = 700;
    CHECK(watcher.RouteWindowMessage(messageWindow, WM_CLIPBOARDUPDATE) == true);
    CHECK(notifications == 1);
    CHECK(watcher.PendingSuppressedNotifications() == 0);
}

TEST_CASE("storage worker snapshot reports queued and active jobs and rejects empty jobs") {
    winclipboardx::StorageWorker worker;
    std::mutex gateMutex;
    std::condition_variable started;
    std::condition_variable release;
    bool firstStarted = false;
    bool allowFirstJobToFinish = false;
    std::vector<int> order;

    const auto initial = worker.Snapshot();
    CHECK(initial.running == false);
    CHECK(initial.stopping == false);
    CHECK(initial.queuedJobs == 0);
    CHECK(initial.activeJobs == 0);

    worker.Start();

    CHECK_THROWS_AS(worker.Post({}), std::invalid_argument);

    worker.Post([&] {
        {
            std::lock_guard<std::mutex> lock(gateMutex);
            firstStarted = true;
        }
        started.notify_one();

        std::unique_lock<std::mutex> lock(gateMutex);
        release.wait(lock, [&] { return allowFirstJobToFinish; });
        order.push_back(1);
    });

    worker.Post([&] { order.push_back(2); });

    {
        std::unique_lock<std::mutex> lock(gateMutex);
        REQUIRE(started.wait_for(lock, 1s, [&] { return firstStarted; }));
    }

    const auto inFlight = worker.Snapshot();
    CHECK(inFlight.running == true);
    CHECK(inFlight.stopping == false);
    CHECK(inFlight.activeJobs == 1);
    CHECK(inFlight.queuedJobs == 1);

    {
        std::lock_guard<std::mutex> lock(gateMutex);
        allowFirstJobToFinish = true;
    }
    release.notify_one();

    worker.WaitForIdle();

    const auto idle = worker.Snapshot();
    CHECK(idle.running == true);
    CHECK(idle.stopping == false);
    CHECK(idle.activeJobs == 0);
    CHECK(idle.queuedJobs == 0);

    worker.Stop();

    const auto stopped = worker.Snapshot();
    CHECK(stopped.running == false);
    CHECK(stopped.stopping == false);
    CHECK(stopped.queuedJobs == 0);
    CHECK(stopped.activeJobs == 0);
    CHECK(order == std::vector<int>{1, 2});
}

TEST_CASE("thumbnail worker queues requests onto one worker lane with injectable processing") {
    winclipboardx::ThumbnailWorker worker;
    std::mutex gateMutex;
    std::condition_variable started;
    std::condition_variable release;
    bool firstStarted = false;
    bool allowFirstJobToFinish = false;
    std::vector<std::wstring> originals;
    std::vector<std::wstring> thumbs;

    worker.SetGenerateHandler([&](const winclipboardx::ThumbnailRequest& request) {
        if (request.originalAbsPath == L"C:\\images\\original\\a.png") {
            {
                std::lock_guard<std::mutex> lock(gateMutex);
                firstStarted = true;
            }
            started.notify_one();

            std::unique_lock<std::mutex> lock(gateMutex);
            release.wait(lock, [&] { return allowFirstJobToFinish; });
        }

        originals.push_back(request.originalAbsPath);
        thumbs.push_back(request.thumbAbsPath);
    });

    CHECK(worker.IsRunning() == false);
    CHECK(worker.PendingRequests() == 0);

    worker.Start();

    CHECK(worker.IsRunning() == true);

    worker.QueueGenerate(L"C:\\images\\original\\a.png", L"C:\\images\\thumbs\\a.png");
    worker.QueueGenerate(L"C:\\images\\original\\b.png", L"C:\\images\\thumbs\\b.png");

    {
        std::unique_lock<std::mutex> lock(gateMutex);
        REQUIRE(started.wait_for(lock, 1s, [&] { return firstStarted; }));
    }

    CHECK(worker.PendingRequests() == 2);

    {
        std::lock_guard<std::mutex> lock(gateMutex);
        allowFirstJobToFinish = true;
    }
    release.notify_one();

    worker.WaitForIdle();

    CHECK(worker.PendingRequests() == 0);

    worker.Stop();

    CHECK(worker.IsRunning() == false);
    CHECK(originals == std::vector<std::wstring>{L"C:\\images\\original\\a.png", L"C:\\images\\original\\b.png"});
    CHECK(thumbs == std::vector<std::wstring>{L"C:\\images\\thumbs\\a.png", L"C:\\images\\thumbs\\b.png"});
}

TEST_CASE("thumbnail worker rejects queueing while stopped") {
    winclipboardx::ThumbnailWorker worker;

    CHECK_THROWS_AS(
        worker.QueueGenerate(L"C:\\images\\original\\a.png", L"C:\\images\\thumbs\\a.png"),
        std::logic_error);
}
