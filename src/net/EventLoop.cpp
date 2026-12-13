#include "net/EventLoop.h"

#include "net/Channel.h"
#include "net/EpollPoller.h"

#include <sys/eventfd.h>
#include <unistd.h>

#include <cerrno>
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
}

//
EventLoop::~EventLoop(){
    assertInLoopThread();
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