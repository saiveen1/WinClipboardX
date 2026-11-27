#include <doctest/doctest.h>

#include "core/DedupPolicy.h"
#include "platform/ClipboardWatcher.h"
#include "storage/StorageWorker.h"

#include <atomic>
#include <chrono>
#include <thread>
#include <vector>

TEST_CASE("dedup policy replaces a duplicate found inside the recent window") {
    winclipboardx::RecentWindow recent;
    recent.limit = 3;
    recent.keys = {L"alpha", L"bravo", L"charlie"};

    const auto action = winclipboardx::DedupPolicy::Evaluate(recent, L"bravo");

    CHECK(action.kind == winclipboardx::DedupActionKind::ReplaceExisting);
    CHECK(action.existingIndex == 1);
}

TEST_CASE("dedup policy inserts when the duplicate is outside the recent window") {
    winclipboardx::RecentWindow recent;
    recent.limit = 2;
    recent.keys = {L"alpha", L"bravo", L"charlie"};

    const auto action = winclipboardx::DedupPolicy::Evaluate(recent, L"charlie");

    CHECK(action.kind == winclipboardx::DedupActionKind::InsertNew);
    CHECK(action.existingIndex == -1);
}

TEST_CASE("storage worker runs queued jobs in posting order on one lane") {
    using namespace std::chrono_literals;

    winclipboardx::StorageWorker worker;
    std::vector<int> order;
    std::atomic<int> concurrentlyRunning{0};
    std::atomic<bool> overlapped{false};

    worker.Start();
    worker.Post([&] {
        if (concurrentlyRunning.fetch_add(1) != 0) {
            overlapped.store(true);
        }
        std::this_thread::sleep_for(10ms);
        order.push_back(1);
        concurrentlyRunning.fetch_sub(1);
    });
    worker.Post([&] {
        if (concurrentlyRunning.fetch_add(1) != 0) {
            overlapped.store(true);
        }
        std::this_thread::sleep_for(10ms);
        order.push_back(2);
        concurrentlyRunning.fetch_sub(1);
    });

    worker.WaitForIdle();
    worker.Stop();

    CHECK(order == std::vector<int>{1, 2});
    CHECK(overlapped.load() == false);
}

TEST_CASE("storage worker stop drains queued work before returning") {
    winclipboardx::StorageWorker worker;
    std::atomic<int> counter{0};

    worker.Start();
    worker.Post([&] { counter.fetch_add(1); });
    worker.Post([&] { counter.fetch_add(1); });
    worker.Stop();

    CHECK(counter.load() == 2);
}

TEST_CASE("clipboard watcher only dispatches notifications while started") {
    winclipboardx::ClipboardWatcher watcher;
    int notifications = 0;

    watcher.NotifyClipboardChanged();

    watcher.Start([&] { ++notifications; });
    watcher.NotifyClipboardChanged();
    watcher.Stop();
    watcher.NotifyClipboardChanged();

    CHECK(notifications == 1);
}

TEST_CASE("clipboard watcher suppresses the next internal paste notification") {
    winclipboardx::ClipboardWatcher watcher;
    int notifications = 0;

    watcher.Start([&] { ++notifications; });
    watcher.SuppressForInternalPaste();
    watcher.NotifyClipboardChanged();
    watcher.NotifyClipboardChanged();
    watcher.Stop();

    CHECK(notifications == 1);
}
