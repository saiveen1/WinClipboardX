#pragma once

#include <condition_variable>
#include <cstddef>
#include <functional>
#include <mutex>
#include <queue>
#include <thread>

namespace winclipboardx {

struct StorageWorkerSnapshot {
    bool running = false;
    bool stopping = false;
    std::size_t queuedJobs = 0;
    std::size_t activeJobs = 0;
};

class StorageWorker {
public:
    explicit StorageWorker(std::size_t maxQueuedJobs = 256) : maxQueuedJobs_(maxQueuedJobs) {}
    StorageWorker(const StorageWorker&) = delete;
    StorageWorker& operator=(const StorageWorker&) = delete;
    ~StorageWorker();

    void Start();
    void Stop(bool discardPending = false);
    void Post(std::function<void()> job);
    bool TryPost(std::function<void()> job);
    void WaitForIdle();
    StorageWorkerSnapshot Snapshot() const;

private:
    void Run();

    std::thread worker_;
    mutable std::mutex mutex_;
    std::condition_variable workAvailable_;
    std::condition_variable idle_;
    std::queue<std::function<void()>> jobs_;
    const std::size_t maxQueuedJobs_;
    std::size_t activeJobs_ = 0;
    bool started_ = false;
    bool stopping_ = false;
};

}  // namespace winclipboardx
