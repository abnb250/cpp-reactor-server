#pragma once

#include <atomic>
#include <memory>
#include <thread>
#include <functional>
#include <mutex>
#include <vector>

namespace reactor{

class Channel;
class EpollPoller;

class EventLoop{
public:
    using Functor = std::function<void()>;

    EventLoop();
    ~EventLoop();

    void loop();
    void quit();

    void updateChannel(Channel* channel);
    void removeChannel(Channel* channel);

    bool isInLoopThread() const {return threadId_ == std::this_thread::get_id(); }
    void assertInLoopThread() const;

    int epfd() const;

    void queueInLoop(Functor cb);

private:
    void doPendingFunctors();

    std::unique_ptr<EpollPoller> poller_;
    const std::thread::id threadId_;
    std::atomic<bool> quit_;
    bool looping_ = false;

    std::mutex pendingMutex_;
    std::vector<Functor> pendingFunctors_;

};

}// namespace reactor