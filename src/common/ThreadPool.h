#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

// 固定大小线程池：阻塞任务模型，任务粒度 = 一次 HTTP 连接
// （服务端响应头固定 Connection: close，一条连接只处理一个请求）。
//
// 队列有界：满了 submit() 返回 false，由调用方做背压（回 503 或直接关连接），
// 避免 100+ 并发连接时任务无限堆积。
class ThreadPool {
public:
    ThreadPool(std::size_t threadCount, std::size_t maxPending)
        : threadCount_(threadCount == 0 ? 1 : threadCount),
          maxPending_(maxPending == 0 ? 1 : maxPending) {
        workers_.reserve(threadCount_);
        for (std::size_t i = 0; i < threadCount_; ++i)
            workers_.emplace_back(&ThreadPool::workerLoop, this);
    }

    ~ThreadPool() { stop(); }

    ThreadPool(const ThreadPool&) = delete;
    ThreadPool& operator=(const ThreadPool&) = delete;

    std::size_t size() const { return threadCount_; }
    std::size_t peakDepth() const { return peakDepth_.load(); }
    std::size_t rejected() const { return rejected_.load(); }

    // 返回 false 表示已停止或队列已满；任务不会被执行。
    bool submit(std::function<void()> job) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (stopping_ || pending_.size() >= maxPending_) {
                rejected_.fetch_add(1);
                return false;
            }
            pending_.push_back(std::move(job));
            const std::size_t depth = pending_.size();
            if (depth > peakDepth_.load()) peakDepth_.store(depth);
        }
        cv_.notify_one();
        return true;
    }

    // 先让 worker 跑完手头任务并退出，再丢弃队列。
    // 任务用 shared_ptr 捕获连接，被丢弃时 shared_ptr 析构 -> 关闭 socket，不泄漏。
    void stop() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (stopping_) return;
            stopping_ = true;
        }
        cv_.notify_all();
        for (std::thread& t : workers_)
            if (t.joinable()) t.join();
        workers_.clear();

        std::deque<std::function<void()>> dropped;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            dropped.swap(pending_);
        }
        // dropped 在此析构，未执行的任务随之释放
    }

private:
    void workerLoop() {
        for (;;) {
            std::function<void()> job;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                cv_.wait(lock, [this] { return stopping_ || !pending_.empty(); });
                if (pending_.empty()) return;  // stopping_ 且队列已空
                job = std::move(pending_.front());
                pending_.pop_front();
            }
            job();
        }
    }

    std::size_t threadCount_;
    std::size_t maxPending_;
    std::vector<std::thread> workers_;
    std::deque<std::function<void()>> pending_;
    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::atomic<std::size_t> peakDepth_{0};
    std::atomic<std::size_t> rejected_{0};
    bool stopping_ = false;
};
