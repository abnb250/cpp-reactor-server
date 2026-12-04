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

    void runInLoop(Functor cb);
    void queueInLoop(Functor cb);

private:
    void wakeup();
    void handleWakeup();
    void doPendingFunctors();

    std::unique_ptr<EpollPoller> poller_;
    std::thread::id threadId_;
    std::atomic<bool> quit_;
    bool looping_ = false;

    int wakeupFd_;
    std::unique_ptr<Channel> wakeupChannel_;

    std::mutex pendingMutex_;
    std::vector<Functor> pendingFunctors_;
    std::atomic<bool> callingPendingFunctors_;

};

}// namespace reactor