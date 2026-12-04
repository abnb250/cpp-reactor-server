// =============================================================================
// day13_runinloop_test.cpp：runInLoop / queueInLoop 的五条语义判据。
//
// 判据（每条都对应一个"你要是写错了就挂"的真实故障）：
//   case1 同线程 runInLoop 必须"当场执行"（返回时标记已置位，不是排队）
//   case2 跨线程 runInLoop 必须在 owner 线程执行，且 <=5ms
//   case3 任务里再 queueInLoop：必须被执行（靠 callingPendingFunctors_ 自唤醒）
//   case4 1000 个跨线程任务：一个都不能丢，总耗时 <=200ms
//   case5 quit + join：<=5ms（Day 11/12 是 ~1000ms，今天不许退回去）
//
// 【设计意图】case1 和 case3 是今天的两个"哲学点"：
//   同线程同步（可以用引用捕获）、跨线程异步并自唤醒（少一条就是永久丢任务）。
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

    reactor::EventLoop baseLoop;
    reactor::EventLoopThreadPool pool(&baseLoop, "run", n);

    std::atomic<int>  syncOk{0};              // case1：同线程同步执行成功次数
    std::atomic<int>  asyncDone{0};           // case2
    std::atomic<int>  asyncWrongThread{0};    // case2：跑错线程的次数
    std::atomic<long long> asyncLatUs{-1};    // case2：投递 → 执行
    std::atomic<int>  nestedDone{0};          // case3
    std::atomic<int>  batchDone{0};           // case4
    std::atomic<std::size_t> nextIdx{0};

    pool.start([&](reactor::EventLoop* l){
        const std::size_t i = nextIdx.fetch_add(1);

        // ---- case1：同线程 runInLoop 必须当场执行 ----
        // 【判据】runInLoop 返回之后，这一行立刻必须看到 1；否则说明它偷偷进了队列。
        // 【补充】这里用引用捕获局部变量是安全的，恰恰因为它是同步执行的 ——
        //   如果 runInLoop 是异步的，这个引用在返回后就悬空了（Day 10 的教训）。
        int hit = 0;
        l->runInLoop([&hit]{ hit = 1; });
        if(hit == 1) syncOk.fetch_add(1);
        std::printf("[io  ] #%zu epfd=%d tid=%lu runInLoop-inline=%d\n",
                    i, l->epfd(), tid(), hit);
    });

    if(pool.loops().empty()){ std::printf("[FAIL] no sub loop\n"); return 2; }
    reactor::EventLoop* const l0 = pool.loops()[0];

    // ---- case2：跨线程 runInLoop ----
    const long long t2 = nowUs();
    l0->runInLoop([&, l0](){
        if(!l0->isInLoopThread()) asyncWrongThread.fetch_add(1);
        asyncLatUs.store(nowUs() - t2);
        asyncDone.fetch_add(1);
        std::printf("[case2] ran on tid=%lu after %lldus\n", tid(), asyncLatUs.load());
    });

    // ---- case3：任务里再 queueInLoop（owner 线程 + 正在执行任务）----
    // 【关键】外层用 runInLoop（从主线程投递，必然入队），内层用 queueInLoop（强制走队列）。
    //   如果 queueInLoop 少了 callingPendingFunctors_ 这一条，内层任务会永久留在队列里，
    //   因为 owner 执行完这一批就会回到 poll(-1) 睡死。
    l0->runInLoop([&, l0](){
        l0->queueInLoop([&](){
            nestedDone.fetch_add(1);
            std::printf("[case3] nested task ran on tid=%lu (self-wakeup ok)\n", tid());
        });
    });

    // ---- case4：1000 个跨线程任务，一个都不能丢 ----
    const long long t4 = nowUs();
    reactor::EventLoop* const lb = pool.loops()[1 % pool.loops().size()];
    for(int k = 0; k < 1000; ++k){
        lb->queueInLoop([&]{ batchDone.fetch_add(1); });
    }

    // ---- 等齐（500ms 上限：跨了就说明有任务永远不执行）----
    const long long deadline = nowUs() + 500000;
    while((asyncDone.load() < 1 || nestedDone.load() < 1 || batchDone.load() < 1000)
          && nowUs() < deadline){
        std::this_thread::sleep_for(std::chrono::microseconds(200));
    }
    const long long batchUs = nowUs() - t4;

    // ---- 先把判据快照下来，再做关停 ----
    // 【这个细节很关键】stop() 会让 loop 在退出前 final drain 一次，那一次会把
    //   "本该丢失"的任务补执行掉。如果在 stop() 之后才读 nestedDone，
    //   反例（少了 callingPendingFunctors_）会假性通过 —— 测试就变成安慰剂了。
    const int syncSnapshot  = syncOk.load();
    const int asyncSnapshot = asyncDone.load();
    const int wrongSnapshot = asyncWrongThread.load();
    const long long asyncLatSnapshot = asyncLatUs.load();
    const int nestedSnapshot = nestedDone.load();
    const int batchSnapshot  = batchDone.load();

    // ---- case5：关停计时 ----
    const long long t5 = nowUs();
    pool.stop();
    const long long stopUs = nowUs() - t5;

    // ---- 汇总 ----
    const bool c1 = (syncSnapshot == static_cast<int>(n));
    const bool c2 = (asyncSnapshot == 1) && (wrongSnapshot == 0)
                    && (asyncLatSnapshot >= 0) && (asyncLatSnapshot <= 5000);
    const bool c3 = (nestedSnapshot == 1);
    const bool c4 = (batchSnapshot == 1000) && (batchUs <= 200000);
    const bool c5 = (stopUs <= 5000);

    std::printf("[main] case1 sync-inline  = %d (%d/%zu loops)\n", c1 ? 1 : 0, syncSnapshot, n);
    std::printf("[main] case2 async-owner  = %d (latency=%lldus)\n", c2 ? 1 : 0, asyncLatSnapshot);
    std::printf("[main] case3 nested-queued= %d (done=%d)\n", c3 ? 1 : 0, nestedSnapshot);
    std::printf("[main] case4 batch        = %d (%d/1000 in %lldus)\n",
                c4 ? 1 : 0, batchSnapshot, batchUs);
    std::printf("[main] case5 stop-fast    = %d (%lldus)\n", c5 ? 1 : 0, stopUs);

    const bool pass = c1 && c2 && c3 && c4 && c5;
    if(!c3){
        std::printf("[hint] case3 失败的最常见原因：queueInLoop 里少了 "
                    "`|| callingPendingFunctors_` —— 任务里投的任务永远不执行\n");
    }
    if(!c5){
        std::printf("[hint] case5 失败的最常见原因：quit() 里少了 wakeup()，"
                    "poll(-1) 永远不回来\n");
    }
    std::printf("[main] result=%s\n", pass ? "PASS" : "FAIL");
    return pass ? 0 : 1;
}
