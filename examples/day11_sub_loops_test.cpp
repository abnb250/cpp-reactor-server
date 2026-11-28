// =============================================================================
// day11_sub_loops_test.cpp：主从 Reactor 的骨架验收——N 个 sub loop 起得来、分得开、停得齐。
//
// 本文件组成（自上而下 5 块）：
//   A 头文件与计时    —— EventLoop / EventLoopThreadPool / steady_clock
//   B sub 身份记录    —— 在各自线程的 init 回调里记 tid / epfd（唯一可信的视角）
//   C 轮询分配自检    —— getNextLoop 连续取 2N+1 次，必须是 0..N-1 循环
//   D 并行关停        —— N 个 loop 一起 quit 再一起 join，计时
//   E 汇总            —— 判据：tid 互异、epfd 互异、分配顺序正确、退出码
//
// 【设计意图】今天不接 socket（Day 12 才干），只回答两个问题：
//   1) N 根线程是不是各自拥有一个 epoll 实例、各自阻塞在 epoll_wait；
//   2) 主线程说停，N 根线程能不能同时、干净地退出来。
// =============================================================================
#include "net/EventLoop.h"
#include "net/EventLoopThreadPool.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <pthread.h>
#include <thread>
#include <vector>

// ---- 块 A：计时 ----
static long long nowMs(){
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

// ---- 块 B：sub 身份 ----
struct SubInfo{
    reactor::EventLoop* loop = nullptr;
    unsigned long tid = 0;
    int epfd = -1;
};

int main(int argc, char** argv){
    const std::size_t n = (argc > 1) ? static_cast<std::size_t>(std::atoi(argv[1])) : 3;
    if(n == 0){
        std::printf("[FAIL] need n >= 1\n");
        return 2;
    }

    std::printf("[main] tid=%lu n=%zu\n", static_cast<unsigned long>(::pthread_self()), n);

    // 主线程的 loop：今天只占位，Day 12 在这里放 Acceptor。
    reactor::EventLoop baseLoop;
    reactor::EventLoopThreadPool pool(&baseLoop, "sub", n);

    std::vector<SubInfo> subs(n);
    std::size_t assigned = 0;   // 只被 sub 线程写；start() 返回后主线程读，靠 startLoop 的锁同步

    pool.start([&subs, &assigned](reactor::EventLoop* l){
        const std::size_t i = assigned++;
        subs[i].loop = l;
        subs[i].tid = static_cast<unsigned long>(::pthread_self());
        subs[i].epfd = l->epfd();
        std::printf("[sub %zu] tid=%lu epfd=%d isInLoopThread=%d\n",
                    i, subs[i].tid, subs[i].epfd, l->isInLoopThread() ? 1 : 0);
    });

    // ---- 块 C：轮询分配自检 ----
    std::printf("[rr] ");
    bool rrOk = true;
    for(std::size_t k = 0; k < 2 * n + 1; ++k){
        reactor::EventLoop* l = pool.getNextLoop();
        std::size_t idx = n;   // n 表示"这一指针不在池子里"
        for(std::size_t i = 0; i < n; ++i){
            if(subs[i].loop == l){ idx = i; break; }
        }
        std::printf("%zu ", idx);
        if(idx != k % n) rrOk = false;
    }
    std::printf("\n");

    // ---- 块 D：让每个 epoll_wait 至少超时返回一次，然后并行关停 ----
    std::this_thread::sleep_for(std::chrono::milliseconds(1200));

    const long long t0 = nowMs();
    pool.stop();
    const long long stopMs = nowMs() - t0;
    std::printf("[life] stop() of %zu loops took %lldms (expect <=1200)\n", n, stopMs);

    // ---- 块 E：汇总 ----
    bool uniqueTid = true, uniqueEpfd = true;
    for(std::size_t i = 0; i < n; ++i){
        if(subs[i].epfd < 0) uniqueEpfd = false;
        for(std::size_t j = i + 1; j < n; ++j){
            if(subs[i].tid == subs[j].tid) uniqueTid = false;
            if(subs[i].epfd == subs[j].epfd) uniqueEpfd = false;
        }
    }
    const bool stopOk = (stopMs <= 1200);
    const bool pass = uniqueTid && uniqueEpfd && rrOk && stopOk;

    std::printf("[main] uniqueTid=%d uniqueEpfd=%d roundRobin=%d stopOk=%d -> %s\n",
                uniqueTid ? 1 : 0, uniqueEpfd ? 1 : 0, rrOk ? 1 : 0, stopOk ? 1 : 0,
                pass ? "PASS" : "FAIL");
    return pass ? 0 : 1;
}
