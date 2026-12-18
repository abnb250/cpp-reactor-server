#pragma once

#include "net/TimerQueue.h"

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

    //day15新增
    // ---- 块 C8：定时器（Day 15 新增）----
    // 【P0-3】这些接口只能在"本 loop 的 owner 线程"调用；
    //   别的线程想加定时器，先 runInLoop 把"添加动作"投过来。
    using TimerCallback = TimerQueue::TimerCallback;
    using TimerId = TimerQueue::TimerId;
    using TimerTimePoint = TimerQueue::TimePoint;

    TimerId runAt(TimerTimePoint when, TimerCallback cb);       // 绝对时间
    TimerId runAfter(double delaySeconds, TimerCallback cb);    // 相对时间
    TimerId runEvery(double intervalSeconds, TimerCallback cb); // 周期
    bool cancelTimer(TimerId timerId);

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

    //day15新增：
    // 【常见坑】成员顺序决定析构顺序：poller_ 在最前，timerQueue_ 在它之后，
    //   这样 ~EventLoop 里手动 reset 时 poller_ 仍然活着，Channel 才能 remove。
    std::unique_ptr<TimerQueue> timerQueue_;    // 每 loop 一个定时器队列

    std::mutex pendingMutex_;
    std::vector<Functor> pendingFunctors_;
    std::atomic<bool> callingPendingFunctors_;

};

}// namespace reactor