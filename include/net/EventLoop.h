#pragma once

#include <atomic>
#include <memory>
#include <thread>

namespace reactor{

class Channel;
class EpollPoller;

class EventLoop{
public:
    EventLoop();
    ~EventLoop();

    void loop();
    void quit();

    void updateChannel(Channel* channel);
    void removeChannel(Channel* channel);

    bool isInLoopThread() const {return threadId_ == std::this_thread::get_id(); }
    void assertInLoopThread() const;

    int epfd() const;

private:
    std::unique_ptr<EpollPoller> poller_;
    const std::thread::id threadId_;
    std::atomic<bool> quit_;
    bool looping_ = false;
};

}// namespace reactor