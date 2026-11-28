#include "net/EventLoopThreadPool.h"

#include "net/EventLoop.h"
#include "net/EventLoopThread.h"

#include <cstdio>
#include <utility>

namespace reactor{

EventLoopThreadPool::EventLoopThreadPool(EventLoop* baseLoop, std::string name, 
                                        std::size_t threadCount)
    : baseLoop_(baseLoop), name_(std::move(name)), threadCount_(threadCount) {}

EventLoopThreadPool::~EventLoopThreadPool(){
    stop();
}

void EventLoopThreadPool::start(const ThreadInitCallback& cb){
    if(started_) return;
    started_ = true;

    threads_.reserve(threadCount_);
    loops_.reserve(threadCount_);
    for(std::size_t i = 0; i < threadCount_; ++i){
        threads_.emplace_back(std::make_unique<EventLoopThread>(name_ + "-" + std::to_string(i)));
    }
    for(auto& t : threads_){
        EventLoop* loop = t->startLoop(cb);
        if(loop) loops_.push_back(loop);
    }
    
    std::printf("[pool:%s] started %zu sub loops, base epfd=%d\n",
                name_.c_str(), loops_.size(), baseLoop_->epfd());
}

EventLoop* EventLoopThreadPool::getNextLoop(){
    if(loops_.empty()) return baseLoop_;
    EventLoop* loop = loops_[next_];
    next_ = (next_ + 1) % loops_.size();
    return loop;
}

// 并行
void EventLoopThreadPool::stop(){
    for(auto& t : threads_) t->quit();
    for(auto& t : threads_) t->join();
    threads_.clear();
    loops_.clear();
    started_ = false;
    next_ = 0;
}

// 串行测试
// void EventLoopThreadPool::stop(){
//     for(auto& t : threads_) t->stopLoop();
//     threads_.clear();
//     loops_.clear();
//     started_ = false;
//     next_ = 0;
// }

}// namespace reactor