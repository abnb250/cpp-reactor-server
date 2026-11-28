#pragma once

#include <condition_variable>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

namespace reactor{

class EventLoop;

class EventLoopThread{
public:
    using ThreadInitCallback = std::function<void(EventLoop*)>;

    explicit EventLoopThread(std::string name = "sub");
    ~EventLoopThread();

    EventLoopThread(const EventLoopThread& ) = delete;
    EventLoopThread& operator=(const EventLoopThread& ) = delete;

    EventLoop* startLoop(ThreadInitCallback cb = ThreadInitCallback());

    void quit();
    void join();
    void stopLoop();

    const std::string& name() const {return name_; }


private:
   void threadFunc(ThreadInitCallback cb);

   const std::string name_;
   std::thread thread_;
   std::mutex mutex_;
   std::condition_variable cv_;
   EventLoop* loop_ = nullptr;
   bool started_ = false;
   bool exited_ = false;
};

}// namespace reactor