#pragma once

#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace reactor{

class EventLoop;
class EventLoopThread;

class EventLoopThreadPool{
public:
    using ThreadInitCallback= std::function<void(EventLoop*)>;

    EventLoopThreadPool(EventLoop* baseLoop, std::string name, std::size_t threadCount);
    ~EventLoopThreadPool();

    EventLoopThreadPool(const EventLoopThreadPool& ) = delete;
    EventLoopThreadPool& operator=(const EventLoopThreadPool& ) = delete;

    void start(const ThreadInitCallback& cb = ThreadInitCallback());
    void stop();

    EventLoop* getNextLoop();

    std::size_t threadCount() const {return threadCount_; }
    const std::vector<EventLoop*>& loops() const {return loops_; }
    const std::string& name() const {return name_; }

private:
    EventLoop* baseLoop_;
    const std::string name_;
    const std::size_t threadCount_;
    std::vector<std::unique_ptr<EventLoopThread> > threads_;
    std::vector<EventLoop*> loops_;
    std::size_t next_ = 0;
    bool started_ = false;
};

}// namespace reactor