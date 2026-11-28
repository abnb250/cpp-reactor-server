// =============================================================================
// day11_loopthread_test.cpp：一根 sub 线程的最小验收——起得来、认得出、停得掉。
//
// 本文件组成（自上而下 5 块）：
//   A 头文件与计时    —— EventLoopThread + steady_clock
//   B 起线程          —— startLoop + 初始化回调里打印 tid / epfd / 线程身份
//   C 让 epoll 真跑   —— 主线程睡 1.2s，足够 sub loop 的 1000ms 超时返回一次
//   D 停线程          —— 计时 stopLoop，用退出码判定
//   E（可选）--wrong-thread：故意从主线程碰 sub loop，演示 assert 当场引爆
//
// 【设计意图】不接 socket：今天只证明"线程 + epoll 实例 + 退出路径"三件事成立，
//   真实的连接分发是 Day 12 的事，别提前把两天的 bug 混在一起。
// =============================================================================
#include "net/EventLoop.h"
#include "net/EventLoopThread.h"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <pthread.h>
#include <thread>

// ---- 块 A：计时 ----
static long long nowMs(){
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

int main(int argc, char** argv){
    const bool wrongThreadDemo = (argc > 1 && std::strcmp(argv[1], "--wrong-thread") == 0);

    std::printf("[main] tid=%lu\n", static_cast<unsigned long>(::pthread_self()));

    // ---- 块 B：起线程 ----
    reactor::EventLoopThread sub("sub-0");
    reactor::EventLoop* loop = sub.startLoop([](reactor::EventLoop* l){
        // 这个 lambda 在 sub 线程里执行：它看到的 tid / epfd 才是"那个线程的视角"。
        std::printf("[sub ] tid=%lu epfd=%d isInLoopThread=%d\n",
                    static_cast<unsigned long>(::pthread_self()),
                    l->epfd(), l->isInLoopThread() ? 1 : 0);
    });

    if(loop == nullptr){
        std::printf("[FAIL] startLoop returned nullptr\n");
        return 1;
    }

    // ---- 块 C：给 epoll_wait 至少一次超时返回的机会 ----
    std::this_thread::sleep_for(std::chrono::milliseconds(1200));

    // ---- 块 E：错误线程访问，当场 abort（只有显式加参数才会走到） ----
    if(wrongThreadDemo){
        std::printf("[demo] touching sub loop from main thread...\n");
        std::fflush(stdout);
        loop->updateChannel(nullptr);   // ← 这一行会被 assertInLoopThread 拦下
        std::printf("[FAIL] wrong-thread access was NOT detected\n");
        return 2;
    }

    // ---- 块 D：停 ----
    const long long t0 = nowMs();
    sub.stopLoop();
    const long long stopMs = nowMs() - t0;

    std::printf("[main] stopLoop took %lldms (expect <=1200)\n", stopMs);
    const bool ok = (stopMs <= 1200);
    std::printf("[main] result=%s\n", ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}
