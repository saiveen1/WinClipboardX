#include <doctest/doctest.h>

#include "storage/ThumbnailWorker.h"

#include <atomic>
#include <chrono>
#include <future>
#include <memory>

TEST_CASE("thumbnail worker destruction joins active work and drops queued cache work") {
    using namespace std::chrono_literals;
    std::promise<void> entered;
    auto enteredFuture = entered.get_future();
    std::promise<void> release;
    auto releaseFuture = release.get_future().share();
    std::atomic<int> completed{0};
    auto worker = std::make_unique<winclipboardx::ThumbnailWorker>(
        [&](const winclipboardx::ThumbnailRequest& request) {
            if (request.originalAbsPath == L"active.png") {
                entered.set_value();
                releaseFuture.wait_for(2s);
            }
            ++completed;
        });
    worker->Start();
    worker->QueueGenerate(L"active.png", L"active-thumb.png");
    const bool began = enteredFuture.wait_for(2s) == std::future_status::ready;
    if (!began) release.set_value();
    REQUIRE(began);
    worker->QueueGenerate(L"queued.png", L"queued-thumb.png");

    std::promise<void> destroying;
    auto destroyingFuture = destroying.get_future();
    auto destroyed = std::async(std::launch::async,
        [worker = std::move(worker), &destroying]() mutable {
            destroying.set_value();
            worker.reset();
        });
    const bool destructionStarted = destroyingFuture.wait_for(2s) == std::future_status::ready;
    CHECK(destructionStarted);
    CHECK(destroyed.wait_for(25ms) == std::future_status::timeout);
    release.set_value();
    REQUIRE(destroyed.wait_for(2s) == std::future_status::ready);
    destroyed.get();
    CHECK(completed == 1);
}
