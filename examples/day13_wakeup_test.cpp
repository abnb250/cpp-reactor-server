// =============================================================================
// day13_wakeup_test.cpp：eventfd 门铃的三条判据——立刻醒 / 醒在 owner 线程 / 关停不拖。
//
// 本文件组成（自上而下 6 块）：
//   A 头文件与计时    —— EventLoop / EventLoopThreadPool / steady_clock（微秒）
//   B 起池 + 记身份   —— init 回调里打印每个 loop 的 epfd 与 tid
//   C 主线程投递      —— 每个 loop 投一个任务，记录"投递 → 执行"的微秒数
//   D 等齐 + 判定     —— 延迟 <= 5000us、任务跑在 owner 线程、一个不少
//   E 空闲窗口        —— 1 秒不投任何任务，留给你用 top 看 CPU 必须是 0%
//   F 关停计时        —— quit + join 应 <= 5ms（Day 11 是 ~1000ms）
//
// 【设计意图】这是 day12_queue_test 的对照实验：
//   Day 12 的期望是 latency ≈ 1000000us（等 poll 超时），今天的期望是 <= 5000us。
//   同一个判据、同一行 queueInLoop 调用，差别只在两处：
//     ① queueInLoop 末尾那 8 字节 write；② poll 的超时从 1000 变回 -1。
// =============================================================================
#include "net/EventLoop.h"
#include "net/EventLoopThreadPool.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <pthread.h>
#include <thread>
#include <vector>

// ---- 块 A：计时 ----
static long long nowUs(){
    using namespace std::chrono;
    return duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count();
}

static unsigned long tid(){
    return static_cast<unsigned long>(::pthread_self());
}

int main(int argc, char** argv){
    const std::size_t n = (argc > 1) ? static_cast<std::size_t>(std::atoi(argv[1])) : 3;
    if(n == 0){ std::printf("[FAIL] need n >= 1\n"); return 2; }

    std::printf("[main] tid=%lu n=%zu\n", tid(), n);

    reactor::EventLoop baseLoop;                                    // 主线程的 loop（今天不接连接）
    reactor::EventLoopThreadPool pool(&baseLoop, "io", n);

    // ---- 块 B：记录每个 loop 的身份 ----
    // 回调在各自 sub 线程里执行，这是唯一能拿到"那个线程视角"的时机。
    std::atomic<std::size_t> nextIdx{0};
    pool.start([&](reactor::EventLoop* l){
        const std::size_t i = nextIdx.fetch_add(1);
        std::printf("[io  ] #%zu epfd=%d tid=%lu\n", i, l->epfd(), tid());
    });

    // ---- 块 C：投递 + 计时 ----
    const long long postedAt = nowUs();
    std::atomic<int> done{0};
    std::atomic<int> wrongThread{0};
    std::vector<long long> lat(n, -1);

    for(std::size_t i = 0; i < n; ++i){
        reactor::EventLoop* target = pool.getNextLoop();
        // 【常见坑】target 必须按值捕获：它是循环里的局部变量，任务执行时这一轮早结束了。
        target->queueInLoop([&, i, target](){
            lat[i] = nowUs() - postedAt;
            // 【判据】任务必须跑在目标 loop 的 owner 线程里，不是主线程代劳。
            if(!target->isInLoopThread()) wrongThread.fetch_add(1);
            std::printf("[task] #%zu epfd=%d tid=%lu latency=%lldus\n",
                        i, target->epfd(), tid(), lat[i]);
            done.fetch_add(1);
        });
    }
    std::printf("[main] posted %zu tasks\n", n);

    // ---- 块 D：等齐 + 判定 ----
    const long long deadline = nowUs() + 3000000;   // 3 秒上限：跨了就说明门铃没响
    while(done.load() < static_cast<int>(n) && nowUs() < deadline){
        std::this_thread::sleep_for(std::chrono::microseconds(200));
    }

    long long maxLat = 0;
    bool allRan = (done.load() == static_cast<int>(n));
    for(std::size_t i = 0; i < n; ++i){
        if(lat[i] < 0) allRan = false;
        if(lat[i] > maxLat) maxLat = lat[i];
    }
    const bool fastEnough    = (maxLat <= 5000);
    const bool noWrongThread = (wrongThread.load() == 0);

    std::printf("[main] maxLatency=%lldus (expect <=5000us, Day12 是 ~1000000us)\n", maxLat);

    // ---- 块 E：空闲窗口 ----
    // 这 1 秒里没有任何任务、也没有 IO。poll(-1) 应该一动不动地睡着。
    std::printf("[main] idle 1000ms ... watch: top -p <pid>  -> CPU ~0%%\n");
    std::fflush(stdout);
    std::this_thread::sleep_for(std::chrono::milliseconds(1000));

    // ---- 块 F：关停计时 ----
    const long long t0 = nowUs();
    pool.stop();                                    // 先全部 quit（各自踹门）再全部 join
    const long long stopUs = nowUs() - t0;
    std::printf("[main] stop took %lldus (expect <=5000us, Day11 是 ~1000000us)\n", stopUs);

    const bool stopFast = (stopUs <= 5000);
    const bool pass = allRan && fastEnough && noWrongThread && stopFast;
    std::printf("[main] allRan=%d fastEnough=%d noWrongThread=%d stopFast=%d -> %s\n",
                allRan ? 1 : 0, fastEnough ? 1 : 0, noWrongThread ? 1 : 0, stopFast ? 1 : 0,
                pass ? "PASS" : "FAIL");
    return pass ? 0 : 1;
}
