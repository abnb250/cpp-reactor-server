#pragma once

#include <condition_variable>
#include <cstddef>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <functional>

namespace reactor{

class ThreadPool {
public:

    explicit ThreadPool(std::size_t threadCount, std::string name = "pool");
    ~ThreadPool();

    ThreadPool(const ThreadPool& ) = delete;
    ThreadPool& operator=(const ThreadPool& ) = delete;

    void start();

    void stop();

    bool enqueue(std::function<void()> task);

    std::size_t pendingTasks() const;

private:
    void workerLoop(std::size_t index);

    std::size_t threadCount_;
    std::string name_;

    mutable std::mutex mutex_;
    std::condition_variable notEmpty_;
    std::deque<std::function<void()>> tasks_;
    std::vector<std::thread> threads_;
    bool running_ = false;
};

}// namespace reactor