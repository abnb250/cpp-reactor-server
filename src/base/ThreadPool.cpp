#include "base/ThreadPool.h"

#include <cstdio>
#include <utility>
#include <pthread.h>
#include <string>

namespace reactor{

ThreadPool::ThreadPool(std::size_t threadCount, std::string name) :
    threadCount_(threadCount == 0 ? 1 : threadCount), name_(std::move(name)) {}

ThreadPool::~ThreadPool() { stop(); }

void ThreadPool::start(){
    std::lock_guard<std::mutex> lock(mutex_);
    if(running_) return;
    running_ = true;
    threads_.reserve(threadCount_);
    for(std::size_t i = 0; i < threadCount_; ++i){
        threads_.emplace_back(&ThreadPool::workerLoop, this, i);
    }
}

void ThreadPool::stop(){
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if(!running_) return;
        running_ = false;
    }
    notEmpty_.notify_all();
    for(auto& t : threads_){
        if(t.joinable()) t.join();
    }
    threads_.clear();
}

bool ThreadPool::enqueue(std::function<void()> task){
    if(!task) return false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if(!running_) return false;
        tasks_.push_back(std::move(task));
    }
    notEmpty_.notify_one();
    return true;
}

std::size_t ThreadPool::pendingTasks() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return tasks_.size();
}

void ThreadPool::workerLoop(std::size_t index) {
    
    std::string tname = name_ + "-" + std::to_string(index);
    if(tname.size() > 15) tname.resize(15);
    ::pthread_setname_np(::pthread_self(), tname.c_str());

    for(;;){
        std::function<void()> task;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            notEmpty_.wait(lock, [this]{return !running_ || !tasks_.empty();});
            if(!running_ && tasks_.empty()) return;
            task = std::move(tasks_.front());
            tasks_.pop_front();
        }
        try{
            task();
        }
        catch(const std::exception& e) {
            std::fprintf(stderr, "[threadpool:%s] task threw: %s\n", 
                        name_.c_str(), e.what());
        }
        catch(...){
            std::fprintf(stderr, "[threadpool:%s] task threw unknown exception\n",
                        name_.c_str());
        }
    }
}

}// namespace reactor