// =============================================================================
// TimerQueue.h：每个 EventLoop 的定时器队列——timerfd + 最小堆。
//
// 本文件组成（自上而下 3 块）：
//   A 头文件与别名 —— chrono / function / memory / unordered_map / vector
//   B public 接口   —— addTimer / cancel / size / now；禁拷贝
//   C private 数据  —— Timer 结构、堆、id->Timer 表、timerfd/Channel
//
// 【设计意图】TimerQueue 不是"定时器线程"：它没有自己的线程、没有自己的循环。
//   timerfd 只是当前 EventLoop 里的一个普通 Channel，超时和 socket 可读走同一条
//   epoll_wait → Channel::handleEvent 路径。所以回调天然在 owner 线程执行，
//   不需要锁，也不会把连接对象带到别的线程。
// =============================================================================
#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <unordered_map>
#include <vector>

namespace reactor{

class EventLoop;
class Channel;

class TimerQueue{
public:
    using TimerCallback = std::function<void()>;
    using TimerId = std::uint64_t;
    using TimePoint = std::chrono::steady_clock::time_point;

    // 无效 id：runEvery 传了非法周期等情况下返回它，调用方不该拿它去 cancel 出问题。
    static constexpr TimerId kInvalidTimerId = 0;

    // 【常见坑】TimerQueue 的构造/析构、addTimer/cancel 都只允许在 owner 线程。
    explicit TimerQueue(EventLoop* loop);
    ~TimerQueue();

    TimerQueue(const TimerQueue&) = delete;
    TimerQueue& operator=(const TimerQueue&) = delete;

    // ---- 【P1-1】要默写的 5 个接口 ----
    //   TimerQueue(EventLoop* loop);
    //   TimerId addTimer(TimerCallback cb, TimePoint when, double intervalSeconds = 0.0);
    //   bool cancel(TimerId id);
    //   std::size_t size() const;
    //   static TimePoint now();
    //
    // 一次性定时器：intervalSeconds == 0，触发后自动从 timers_ 摘除。
    // 周期定时器：intervalSeconds > 0，触发后按周期重新入堆，同一个 id 可 cancel。
    // 返回值是 TimerId（不是指针）：调用方只保存一个整数，不拥有 Timer 对象。
    TimerId addTimer(TimerCallback cb, TimePoint when,
                     double intervalSeconds = 0.0);

    // 【P0-4】取消成功返回 true；已触发/已取消/从未存在返回 false。
    bool cancel(TimerId id);

    // 当前仍有效的定时器数（不含已取消、还没从堆里被弹掉的项）。
    std::size_t size() const { return timers_.size(); }

    // 单调时钟：不受系统时间被手动修改的影响；所有 when 都用它。
    static TimePoint now() { return std::chrono::steady_clock::now(); }

private:
    struct Timer{
        TimerId id;
        TimePoint when;              // 绝对到期时间
        double intervalSeconds;      // 0 = 一次性；>0 = 周期
        TimerCallback callback;
        bool cancelled = false;
    };
    using TimerPtr = std::shared_ptr<Timer>;

    // 【P0-2】最小堆：std::push_heap/pop_heap 默认是最大堆，
    //   传入"a 比 b 晚"的比较器后，堆顶变成"最早到期"的那个。
    //   同一时刻再按 id 升序，保证先注册的先触发，结果可复现。
    struct Later{
        bool operator()(const TimerPtr& a, const TimerPtr& b) const{
            if(a->when != b->when) return a->when > b->when;
            return (a->id > b->id);
        }
    };
    using Heap = std::vector<TimerPtr>;

    void pushTimer(TimerPtr timer);
    TimerPtr popTimer();
    void cleanCancelledTop();

    void handleRead();        // timerfd 可读：读掉计数 → 触发到期项
    void runExpired();        // 弹出所有 when <= now 的项并执行回调
    void rearmTimerFd();      // 把 timerfd 重新对准堆顶（或 disarm）
    void disarmTimerFd();

    EventLoop* loop_;
    int timerfd_ = -1;
    std::unique_ptr<Channel> timerfdChannel_;
    Heap heap_;                                   // 最小堆：所有尚未处理的 Timer
    std::unordered_map<TimerId, TimerPtr> timers_; // id -> 有效 Timer；取消时摘掉
    TimerId nextId_ = 1;
};

}//namespace reactor
