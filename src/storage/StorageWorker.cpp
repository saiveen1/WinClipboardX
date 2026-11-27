#include "storage/StorageWorker.h"

#include <stdexcept>
#include <utility>

namespace winclipboardx {

StorageWorker::~StorageWorker() {
    Stop();
}

void StorageWorker::Start() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (started_) {
        return;
    }

    stopping_ = false;
    started_ = true;
    worker_ = std::thread(&StorageWorker::Run, this);
}

void StorageWorker::Stop(const bool discardPending) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!started_) {
            return;
        }

        stopping_ = true;
        if (discardPending) {
            jobs_ = {};
        }
    }

    workAvailable_.notify_all();
    if (worker_.joinable()) {
        worker_.join();
    }

    std::lock_guard<std::mutex> lock(mutex_);
    started_ = false;
    stopping_ = false;
}

void StorageWorker::Post(std::function<void()> job) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!job) {
        throw std::invalid_argument("StorageWorker job must be callable");
    }

    if (!started_ || stopping_) {
        throw std::logic_error("StorageWorker must be running before Post");
    }

    if (jobs_.size() >= maxQueuedJobs_) {
        throw std::overflow_error("StorageWorker queue is full");
    }

    jobs_.push(std::move(job));
    workAvailable_.notify_one();
}

void StorageWorker::WaitForIdle() {
    std::unique_lock<std::mutex> lock(mutex_);
    idle_.wait(lock, [this] { return jobs_.empty() && activeJobs_ == 0; });
}

bool StorageWorker::TryPost(std::function<void()> job) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!job || !started_ || stopping_ || jobs_.size() >= maxQueuedJobs_) {
        return false;
    }
    jobs_.push(std::move(job));
    workAvailable_.notify_one();
    return true;
}

StorageWorkerSnapshot StorageWorker::Snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return {
        started_,
        stopping_,
        jobs_.size(),
        activeJobs_,
    };
}

void StorageWorker::Run() {
    std::unique_lock<std::mutex> lock(mutex_);
    for (;;) {
        workAvailable_.wait(lock, [this] { return stopping_ || !jobs_.empty(); });
        if (stopping_ && jobs_.empty()) {
            break;
        }

        auto job = std::move(jobs_.front());
        jobs_.pop();
        ++activeJobs_;

        lock.unlock();
        try {
            job();
        } catch (...) {
        }
        lock.lock();

        --activeJobs_;
        if (jobs_.empty() && activeJobs_ == 0) {
            idle_.notify_all();
        }
    }

    idle_.notify_all();
}

}  // namespace winclipboardx
