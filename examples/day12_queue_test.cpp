// =============================================================================
// day12_queue_test.cpp：跨线程投递的三条判据——能执行 / 在 owner 线程 / 欠 1 秒。
//
// 本文件组成（自上而下 5 块）：
//   A 头文件与计时    —— EventLoop / EventLoopThreadPool / steady_clock
//   B 起池 + 记身份   —— init 回调里记每个 loop 的 epfd 与 tid（唯一可信的视角）
//   C 主线程投递      —— 每个 loop 投一个任务，记录"投递时刻 → 执行时刻"
//   D 等结果并判定    —— 最长延迟必须落在 (0, 1100]ms：这就是今天欠的债
//   E --direct 反例   —— 主线程直接调 sub loop 的 updateChannel，现场演示 abort
//
// 【设计意图】今天不接 socket。连接分配是下一节的事，
//   本节只回答一个问题：主线程能不能安全地把"动作"交给 sub 线程，代价是多少。
// =============================================================================
#include "net/EventLoop.h"
#include "net/EventLoopThreadPool.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <pthread.h>
#include <thread>
#include <vector>

// ---- 块 A：计时 ----
static long long nowMs(){
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

static unsigned long tid(){
    return static_cast<unsigned long>(::pthread_self());
}

int main(int argc, char** argv){
    std::size_t n = 3;
    bool direct = false;
    for(int i = 1; i < argc; ++i){
        if(std::strcmp(argv[i], "--direct") == 0) direct = true;
        else n = static_cast<std::size_t>(std::atoi(argv[i]));
    }
    if(n == 0){ std::printf("[FAIL] need n >= 1\n"); return 2; }

    std::printf("[main] tid=%lu n=%zu\n", tid(), n);

    reactor::EventLoop baseLoop;
    reactor::EventLoopThreadPool pool(&baseLoop, "io", n);

    // ---- 块 B：记录每个 loop 的身份 ----
    // 回调在每个 sub 线程里执行（这是唯一能拿到"那个线程视角"的时机），
    // 所以 tid / epfd 只能在这里取，主线程事后打印的 tid 永远是主线程的。
    // 下标用 atomic 发放，避免两个线程拿到同一个编号。
    std::atomic<std::size_t> nextIdx{0};

    pool.start([&](reactor::EventLoop* l){
        const std::size_t i = nextIdx.fetch_add(1);
        std::printf("[io  ] #%zu epfd=%d tid=%lu\n", i, l->epfd(), tid());
    });

    // ---- 块 C：主线程投递 ----
    const long long postedAt = nowMs();
    std::atomic<int> done{0};
    std::vector<long long> latency(n, -1);

    for(std::size_t i = 0; i < n; ++i){
        reactor::EventLoop* target = pool.getNextLoop();
        // 【常见坑】target 必须按值捕获：它是循环里的局部变量，任务执行时这一轮早结束了，
        //   按引用捕获拿到的是悬空引用（而且每轮还会被下一次 getNextLoop 覆盖）。
        target->queueInLoop([&, i, target](){
            latency[i] = nowMs() - postedAt;
            std::printf("[task] #%zu epfd=%d tid=%lu latency=%lldms\n",
                        i, target->epfd(), tid(), latency[i]);
            done.fetch_add(1);
        });
    }
    std::printf("[main] posted %zu tasks\n", n);

    // ---- 块 D：等结果并判定 ----
    const long long deadline = nowMs() + 3000;
    while(done.load() < static_cast<int>(n) && nowMs() < deadline){
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }

    bool pass = (done.load() == static_cast<int>(n));
    long long maxLatency = 0;
    for(std::size_t i = 0; i < n; ++i){
        if(latency[i] < 0) pass = false;
        if(latency[i] > maxLatency) maxLatency = latency[i];
    }
    // 超过 1100ms 说明你连"超时兜底"都没有；等于 0 说明你已经偷偷加了唤醒（那是 Day 13）。
    if(maxLatency > 1100) pass = false;

    std::printf("[main] maxLatency=%lldms (expect <=1100, 这就是今天的欠债)\n", maxLatency);
    std::printf("[main] result=%s\n", pass ? "PASS" : "FAIL");

    // ---- 块 E：反例——主线程直接碰 sub loop ----
    if(direct){
        std::printf("[demo] calling updateChannel on a sub loop from main thread...\n");
        std::fflush(stdout);
        pool.loops()[0]->updateChannel(nullptr);   // assertInLoopThread 在这里 abort
        std::printf("[FAIL] wrong-thread access was NOT detected\n");
        return 2;
    }

    pool.stop();
    return pass ? 0 : 1;
}
