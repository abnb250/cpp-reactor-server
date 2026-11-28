#include "net/EventLoop.h"

#include "net/Channel.h"
#include "net/EpollPoller.h"

#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <vector>

namespace reactor{

static constexpr int kPollTimeoutMs = 1000;

EventLoop::EventLoop() :
    poller_(std::make_unique<EpollPoller>()),
    threadId_(std::this_thread::get_id()), 
    quit_(false) {}

EventLoop::~EventLoop() = default;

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
    }
    looping_ = false;
}

void EventLoop::quit(){
    quit_.store(true, std::memory_order_relaxed);
}

void EventLoop::updateChannel(Channel* channel){
    assertInLoopThread();
    poller_->updateChannel(channel);
}

void EventLoop::removeChannel(Channel* channel){
    assertInLoopThread();
    poller_->removeChannel(channel);
}

void EventLoop::assertInLoopThread() const {
    if(isInLoopThread()) return;
    std::fprintf(stderr, "[FATAL] EventLoop(epfd=%d) used from wrong thread\n",epfd());
    std::cerr << "current: " << std::this_thread::get_id() << '\n'
              << "owner  : " << threadId_ << '\n';
    std::abort();
}

int EventLoop::epfd() const {
    return poller_->epfd();
}

}// namespace reactor