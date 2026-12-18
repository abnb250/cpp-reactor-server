#include "net/EventLoop.h"

#include "net/Channel.h"
#include "net/EpollPoller.h"

#include <sys/eventfd.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <utility>
#include <vector>

namespace reactor{

static constexpr int kPollTimeoutMs = -1;

//
EventLoop::EventLoop()
    : poller_(std::make_unique<EpollPoller>()),
      threadId_(std::this_thread::get_id()),
      quit_(false),
      wakeupFd_(::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC)),
      wakeupChannel_(nullptr),
      callingPendingFunctors_(false) {

    if(wakeupFd_ < 0){
        std::perror("eventfd");
        std::abort();
    }

    wakeupChannel_ = std::make_unique<Channel>(this, wakeupFd_);
    wakeupChannel_->setReadCallback([this](){handleWakeup(); });
    wakeupChannel_->enableReading();

    // day15新增，定时器队列
    // 放在门铃之后、EventLoop 构造返回之前：此时 poller_ 已就绪，
    // TimerQueue 构造里的 Channel::enableReading 才能正确 ADD 到 epoll。
    timerQueue_ = std::make_unique<TimerQueue>(this);
}

//
EventLoop::~EventLoop(){
    assertInLoopThread();

    // day15新增
    // 先摘定时器 Channel（内部 disableAll → ~Channel → close(timerfd)），再摘门铃。
    timerQueue_.reset();

    wakeupChannel_->disableAll();
    wakeupChannel_.reset();
    ::close(wakeupFd_);
    wakeupFd_ = -1;
}

void EventLoop::loop(){
    assertInLoopThread();
    looping_ = true;

    std::vector<ActiveChannel> activeChannels;
    while(!quit_.load(std::memory_order_relaxed)){
        activeChannels.clear();
        poller_->poll(kPollTimeoutMs, activeChannels);
        for(auto& ac : activeChannels){
            ac.channel->handleEvent(ac.revents);
        }
        doPendingFunctors();
    }
    doPendingFunctors();
}

//
void EventLoop::quit(){
    quit_.store(true, std::memory_order_relaxed);
    if(!isInLoopThread()){
        wakeup();
    }
}

void EventLoop::updateChannel(Channel* channel){
    assertInLoopThread();
    poller_->updateChannel(channel);
}

void EventLoop::removeChannel(Channel* channel){
    assertInLoopThread();
    poller_->removeChannel(channel);
}

void EventLoop::assertInLoopThread() const{
    if(isInLoopThread()) return;
    std::fprintf(stderr, "[FATAL] EventLoop(epfd=%d) used from wrong thread\n", epfd());
    std::cerr << "        current : " << std::this_thread::get_id()
              << "\n        owner   : " << threadId_ << std::endl;
    std::abort();
}

int EventLoop::epfd() const{
    return poller_->epfd();
}

//
void EventLoop::queueInLoop(Functor cb){
    {
        std::lock_guard<std::mutex> lock(pendingMutex_);
        pendingFunctors_.push_back(std::move(cb));
    }

    if(!isInLoopThread()
     || callingPendingFunctors_.load(std::memory_order_relaxed)
    ){
        wakeup();
    }
}

// void EventLoop::queueInLoop(Functor cb){
//     if(!isInLoopThread() || callingPendingFunctors_.load(std::memory_order_relaxed)){
//         wakeup();                   // ← 错：先踹门
//     }
//     {
//         std::lock_guard<std::mutex> lock(pendingMutex_);
//         pendingFunctors_.push_back(std::move(cb));   // ← 再入队
//     }
// }


void EventLoop::runInLoop(Functor cb){
    if(isInLoopThread()){
        cb();
    }
    else{
        queueInLoop(std::move(cb));
    }
}

// day15新增 块 I：定时器接口
// 【P0-3】所有入口第一句都是 assertInLoopThread()：
//   从别的线程直接调 runAfter 会当场 abort，而不是悄悄埋一个数据竞争。
EventLoop::TimerId EventLoop::runAt(TimerTimePoint when, TimerCallback cb){
    assertInLoopThread();
    return timerQueue_->addTimer(std::move(cb), when, 0.0);
}

EventLoop::TimerId EventLoop::runAfter(double delaySeconds, TimerCallback cb){
    assertInLoopThread();
    if(delaySeconds < 0.0) delaySeconds = 0.0;
    const auto delay = 
        std::chrono::duration_cast<std::chrono::steady_clock::duration>(
            std::chrono::duration<double>(delaySeconds));
    return timerQueue_->addTimer(std::move(cb), TimerQueue::now() + delay, 0.0);
}

EventLoop::TimerId EventLoop::runEvery(double intervalSeconds, TimerCallback cb){
    assertInLoopThread();
    if(!(intervalSeconds > 0.0)){
        std::fprintf(stderr, "[loop] runEvery interval must be >0 \n");
        return TimerQueue::kInvalidTimerId;
    }
    if(intervalSeconds < 0.001) intervalSeconds = 0.001;
    const auto interval = 
        std::chrono::duration_cast<std::chrono::steady_clock::duration>(
            std::chrono::duration<double>(intervalSeconds));
    return timerQueue_->addTimer(std::move(cb), TimerQueue::now() + interval, intervalSeconds);
}

bool EventLoop::cancelTimer(TimerId timerId){
    assertInLoopThread();
    return timerQueue_->cancel(timerId);
}

//
void EventLoop::wakeup(){
    uint64_t one = 1;
    ssize_t n = ::write(wakeupFd_, &one, sizeof(one));
    if(n != static_cast<ssize_t>(sizeof(one))){
        std::fprintf(stderr, "[loop] wakup write failed: %s\n", std::strerror(errno));
    }
}

//
void EventLoop::handleWakeup(){
    uint64_t one = 0;
    ssize_t n = ::read(wakeupFd_, &one, sizeof(one));
    if(n != static_cast<ssize_t>(sizeof(one))){
        if(errno != EAGAIN && errno != EWOULDBLOCK){
            std::fprintf(stderr, "[loop] wakeup read failed: %s\n", std::strerror(errno));
        }
    }
}

void EventLoop::doPendingFunctors(){
    std::vector<Functor> functors;
    callingPendingFunctors_.store(true, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lock(pendingMutex_);
        functors.swap(pendingFunctors_);
    }
    for(auto& f : functors){
        f();
    }
    callingPendingFunctors_.store(false, std::memory_order_relaxed);
}

}// namespace reactor