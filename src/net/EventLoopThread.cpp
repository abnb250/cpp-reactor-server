#include "net/EventLoopThread.h"

#include "net/EventLoop.h"

#include <pthread.h>
#include <cstdio>
#include <utility>

namespace reactor{

EventLoopThread::EventLoopThread(std::string name) : 
    name_(name_.empty() ? std::string("sub") : std::move(name) ){}

EventLoopThread::~EventLoopThread(){
    stopLoop();
}

void EventLoopThread::threadFunc(ThreadInitCallback cb){
    std::string tname = name_;
    if(tname.size() > 15) tname.reserve(15);
    ::pthread_setname_np(::pthread_self(), tname.c_str());

    EventLoop loop;

    if(cb){
        try{
            cb(&loop);
        }
        catch(...){
            std::fprintf(stderr, "[loopthread:%s] init callback threw\n",
                        tname.c_str());
        }
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        loop_ = &loop;
    }
    cv_.notify_one();

    loop.loop();

    {
        std::lock_guard<std::mutex> lock(mutex_);
        loop_ = nullptr;
        exited_ = true;
    }
    cv_.notify_one();
}

EventLoop* EventLoopThread::startLoop(ThreadInitCallback cb){
    std::unique_lock<std::mutex> lock(mutex_);
    if(started_) return loop_;
    started_ = true;
    thread_ = std::thread(&EventLoopThread::threadFunc, this, cb);
    cv_.wait(lock, [this]{return loop_ != nullptr || exited_; });
    return loop_;
}

void EventLoopThread::quit(){
    EventLoop* loop = nullptr;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        loop = loop_;
    }
    if(loop) loop->quit();
}

void EventLoopThread::join(){
    if(thread_.joinable()) thread_.join();
}

void EventLoopThread::stopLoop(){
    quit();
    join();
}

}// namespace reactor