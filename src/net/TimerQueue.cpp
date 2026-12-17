// =============================================================================
// TimerQueue.cpp：把"时间"接进事件循环。
//
// 本文件组成（自上而下 5 块）：
//   A 包含与构造  —— timerfd_create；包成 Channel；注册 EPOLLIN
//   B 添加 / 取消 —— 入 map + 入堆；取消标记 + 从 map 摘除
//   C 到期触发    —— handleRead 读 timerfd；runExpired 弹堆并回调
//   D 重新武装    —— 指向堆顶；空堆则 disarm；清理堆顶取消项
//   E 堆辅助      —— push/pop/clean
//
// 【设计意图】TimerQueue 不 sleep、不轮询。它只做两件事：
//   1) 每次"最早到期时间"变化时，用 timerfd_settime 告诉内核；
//   2) 内核到点后把 timerfd 变可读，剩下的就是一次普通的 handleRead。
// =============================================================================
#include "net/TimerQueue.h"

#include "net/Channel.h"
#include "net/EventLoop.h"

#include <sys/timerfd.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <exception>
#include <utility>

namespace reactor{

// ---- 块 A：timerfd 与构造 ----
TimerQueue::TimerQueue(EventLoop* loop)
    : loop_(loop),
      // 【P0-1】 CLOCK_MONOTONIC：单调时钟；
      //         NONBLOCK：handleRead 里能被 EAGAIN 保护；
      //         CLOEXEC：fork/exec 后不把这个 fd 漏给子进程。
      // timerfd(::timerfd_create(CLOCK_MONOTONIC, TFD_NONNLOCK | TFD_CLOEXEC))
      timerfd_(::timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC)) {

    loop_->assertInLoopThread();
    if(timerfd_ < 0){
        std::perror("timerfd_create");
        std::abort();
    }

    // 和 wakeupChannel_ 一样：timerfd 没有任何特权，走普通 Channel 注册。
    timerfdChannel_ = std::make_unique<Channel>(loop_, timerfd_);
    timerfdChannel_->setReadCallback([this](){handleRead(); });
    timerfdChannel_->enableReading();
}

TimerQueue::~TimerQueue(){
    loop_->assertInLoopThread();
    // 顺序同 EventLoop 的析构：先摘 Channel，再关 fd。
    // 先 close 再让 ~Channel 去 removeChannel → 对失效 fd 做 epoll_ctl。
    timerfdChannel_->disableAll();
    timerfdChannel_.reset();
    if(timerfd_ >= 0){
        ::close(timerfd_);
        timerfd_ = -1;
    }
}

// ---- 块 B：添加 / 取消 ----
TimerQueue::TimerId TimerQueue::addTimer(TimerCallback cb, TimePoint when,
                                         double intervalSeconds){
    loop_->assertInLoopThread();

    // 周期下限 1ms：避免 duration_cast 变成 0 后，runExpired 里原地打转。
    if(intervalSeconds > 0.0 && intervalSeconds < 0.001){
        intervalSeconds = 0.001;
    }

    auto timer = std::make_shared<Timer>();
    timer->id = nextId_++;
    timer->when = when;
    timer->intervalSeconds = intervalSeconds;
    timer->callback = std::move(cb);

    timers_[timer->id] = timer;
    pushTimer(timer);

    // 【P0-1】每次 add 都可能出现更早的 deadline，必须重新对准 timerfd。
    //   【常见坑】只在堆原本为空时武装 → 后加的更早定时器要等旧闹钟响。
    rearmTimerFd();
    return timer->id;
}

bool TimerQueue::cancel(TimerId id){
    loop_->assertInLoopThread();

    auto it = timers_.find(id);
    if(it == timers_.end()){
        return false;   // 已经触发过 / 已经取消过 / 从未存在
    }

    // 【P0-4】只做 O(1) 的标记 + 从 map 摘除；
    //   堆里的旧节点不动，等它到堆顶时由 cleanCancelledTop 弹掉。
    it->second->cancelled = true;
    timers_.erase(it);

    // 如果刚取消的是堆顶，timerfd 还指着它 → 必须重新对准新的堆顶。
    rearmTimerFd();
    return true;
}

// ---- 块 C：到期触发 ----
void TimerQueue::handleRead(){
    uint64_t expirations = 0;
    ssize_t n;
    do{
        n = ::read(timerfd_, &expirations, sizeof(expirations));
    }while(n < 0 && errno == EINTR);

    if(n < 0 && errno != EAGAIN && errno != EWOULDBLOCK){
        std::fprintf(stderr, "[timer] read timerfd failed: %s\n", std::strerror(errno));
    }

    // 【BAD-1 的雷】这个 read 不能省：timerfd 是 LT，未读会一直 EPOLLIN。
    // 读出来的 expirations 是"到期次数"，我们不需要它：堆里 when <= now 的项才作数。
    runExpired();
}

void TimerQueue::runExpired(){
    for(;;){
        cleanCancelledTop();
        if(heap_.empty()) break;

        const TimePoint now = TimerQueue::now();
        if(heap_.front()->when > now) break;   // 堆顶还没到点，后面的更晚

        TimerPtr timer = popTimer();

        // 取消/一次性触发后 map 已摘除；这里再兜一层，防止惰性删除的旧节点被执行。
        if(timer->cancelled) continue;
        auto alive = timers_.find(timer->id);
        if(alive == timers_.end()) continue;

        if(timer->intervalSeconds > 0.0){
            // 【P0-5】周期项：先把下一次入堆，再执行回调。
            //   这样回调里 cancelTimer(id) 能取消掉"下一次"；
            //   反过来（先回调再入堆）会把已经取消的项重新放回去。
            const auto interval =
                std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                    std::chrono::duration<double>(timer->intervalSeconds));
            timer->when += interval;
            if(timer->when <= now){
                timer->when = now + interval;   // 落后太多就跳过已错过的周期，不补发
            }
            pushTimer(timer);
        }else{
            timers_.erase(alive);
        }

        if(timer->callback){
            try{
                timer->callback();
            }catch(const std::exception& e){
                std::fprintf(stderr, "[timer] callback threw: %s\n", e.what());
            }catch(...){
                std::fprintf(stderr, "[timer] callback threw unknown exception\n");
            }
        }
        // 回调里可能 addTimer/cancelTimer —— 它们也会 rearmTimerFd；
        // 循环结束后我们还会再对准一次，保证最后一定指向堆顶。
    }

    rearmTimerFd();
}

// ---- 块 D：重新武装 ----
void TimerQueue::rearmTimerFd(){
    cleanCancelledTop();
    if(heap_.empty()){
        disarmTimerFd();
        return;
    }

    const TimePoint when = heap_.front()->when;
    const TimePoint now = TimerQueue::now();
    auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(when - now).count();

    // 已经过期：设 1ns，尽快让内核通知；不要传 0，0 的含义是"解除武装"。
    if(ns < 1) ns = 1;

    itimerspec its{};
    its.it_value.tv_sec = static_cast<time_t>(ns / 1000000000LL);
    its.it_value.tv_nsec = static_cast<long>(ns % 1000000000LL);

    // 用相对时间（flags = 0）：每次调用都从"现在"开始数 ns。
    if(::timerfd_settime(timerfd_, 0, &its, nullptr) < 0){
        std::fprintf(stderr, "[timer] timerfd_settime failed: %s\n", std::strerror(errno));
    }
}

void TimerQueue::disarmTimerFd(){
    itimerspec its{};   // 全 0：解除武装，不再产生 EPOLLIN
    if(::timerfd_settime(timerfd_, 0, &its, nullptr) < 0){
        std::fprintf(stderr, "[timer] timerfd disarm failed: %s\n", std::strerror(errno));
    }
}

// ---- 块 E：堆辅助 ----
void TimerQueue::pushTimer(TimerPtr timer){
    heap_.push_back(std::move(timer));
    std::push_heap(heap_.begin(), heap_.end(), Later{});
}

TimerQueue::TimerPtr TimerQueue::popTimer(){
    std::pop_heap(heap_.begin(), heap_.end(), Later{});
    TimerPtr timer = heap_.back();
    heap_.pop_back();
    return timer;
}

void TimerQueue::cleanCancelledTop(){
    while(!heap_.empty() && heap_.front()->cancelled){
        popTimer();
    }
}

}//namespace reactor
