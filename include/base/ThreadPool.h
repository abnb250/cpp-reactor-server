#pragma once

#include <condition_variable>
#include <cstddef>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <functional>
#include <future>
#include <memory>
#include <stdexcept>
#include <type_traits>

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

    template <typename F, typename... Args>
    auto submit(F&& f, Args&&... args)
        ->std::future<typename std::invoke_result<std::decay_t<F>, std::decay_t<Args>...>::type>;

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

template<typename F, typename... Args>
auto ThreadPool::submit(F&& f, Args&&... args)
    -> std::future< typename std::invoke_result< std::decay_t<F>, std::decay_t<Args>... >::type >{
    
    using Ret = typename std::invoke_result<std::decay_t<F>, std::decay_t<Args>...>::type;

    auto task = std::make_shared<std::packaged_task<Ret()>>(
        std::bind(std::forward<F>(f), std::forward<Args>(args)...)
    );

    std::future<Ret> fut = task->get_future();
    if(!enqueue( [task] {(*task)(); } ) ){
        throw std::runtime_error("Threadpool::submit: pool is stopped");
    }
    return fut;
}

}// namespace reactor