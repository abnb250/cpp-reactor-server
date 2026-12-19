// =============================================================================
// day15_timer_test.cpp：TimerQueue 的七条判据。
//
// 用法：./day15_timer_test [runSeconds]
//   默认 0.5 秒；反例（比如 BAD-1）想用 top 看 CPU 时传 5 秒。
//
// 本文件组成（自上而下 4 块）：
//   A 工具        —— 毫秒打印 / tid
//   B base loop   —— 顺序 / 取消 / 同刻 tie / 周期 / 回调重注册
//   C sub loops   —— 两个 sub loop 各自装一个定时器，验证线程归属
//   D 汇总        —— 在 base loop 上定时检查并 quit
// =============================================================================
#include "net/EventLoop.h"
#include "net/EventLoopThreadPool.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <pthread.h>
#include <string>
#include <thread>
#include <vector>

// ---- 块 A：工具 ----
static unsigned long tid(){
    return static_cast<unsigned long>(::pthread_self());
}

static long long nowMs(){
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

int main(int argc, char** argv){
    std::setvbuf(stdout, nullptr, _IOLBF, 0);

    double runSeconds = (argc > 1) ? std::atof(argv[1]) : 0.5;
    if(runSeconds < 0.2) runSeconds = 0.2;

    reactor::EventLoop baseLoop;
    const unsigned long mainTid = tid();
    const long long startMs = nowMs();
    std::printf("[main] tid=%lu run=%.2fs\n", mainTid, runSeconds);

    reactor::EventLoopThreadPool pool(&baseLoop, "timer", 2);
    pool.start([](reactor::EventLoop* loop){
        std::printf("[pool] ready epfd=%d tid=%lu\n", loop->epfd(), tid());
    });

    int failures = 0;
    bool wrongThread = false;

    auto checkBaseThread = [&](){
        if(tid() != mainTid){
            wrongThread = true;
            std::printf("[ERROR] base timer ran on tid=%lu, expect=%lu\n", tid(), mainTid);
        }
    };

    // ---- 块 B1：顺序（10 < 25 < 40）----
    std::vector<std::string> order;
    auto addOrder = [&](int delayMs, const char* label){
        baseLoop.runAfter(delayMs / 1000.0, [&, label](){
            checkBaseThread();
            order.emplace_back(label);
            std::printf("[order] %s at +%lldms tid=%lu\n",
                        label, nowMs() - startMs, tid());
        });
    };
    addOrder(40, "40");
    addOrder(10, "10");
    addOrder(25, "25");

    // ---- 块 B2：取消（30ms 的定时器在 loop 启动前就被取消）----
    int canceledFired = 0;
    auto cancelId = baseLoop.runAfter(0.030, [&](){
        checkBaseThread();
        ++canceledFired;
        std::printf("[cancel] UNEXPECTED: canceled timer fired!\n");
    });
    const bool cancelOk = baseLoop.cancelTimer(cancelId);
    const bool cancelAgain = baseLoop.cancelTimer(cancelId);

    // ---- 临时：取消一个 1s 后触发的定时器 ----
    // auto longId = baseLoop.runAfter(1.0, [](){
    //     std::printf("[cancel] UNEXPECTED: 1s timer fired!\n");
    // });
    // baseLoop.cancelTimer(longId);

    // ---- 块 B3：同一绝对时刻，按注册顺序触发（A 先于 B）----
    std::vector<std::string> tieOrder;
    const auto tieWhen = reactor::TimerQueue::now() + std::chrono::milliseconds(70);
    baseLoop.runAt(tieWhen, [&](){
        checkBaseThread();
        tieOrder.emplace_back("A");
        std::printf("[tie] A tid=%lu\n", tid());
    });
    baseLoop.runAt(tieWhen, [&](){
        checkBaseThread();
        tieOrder.emplace_back("B");
        std::printf("[tie] B tid=%lu\n", tid());
    });

    // ---- 块 B4：周期定时器，自己取消自己（拍到 3 次就停）----
    int periodicCount = 0;
    reactor::EventLoop::TimerId periodicId = 0;
    periodicId = baseLoop.runEvery(0.030, [&](){
        checkBaseThread();
        ++periodicCount;
        std::printf("[periodic] tick=%d tid=%lu\n", periodicCount, tid());
        if(periodicCount == 3){
            const bool ok = baseLoop.cancelTimer(periodicId);
            std::printf("[periodic] cancel self id=%llu ok=%d\n",
                        static_cast<unsigned long long>(periodicId), ok ? 1 : 0);
        }
    });

    // ---- 块 B5：回调里再注册下一次（Day 13 debug-log 的预演场景）----
    int chainCount = 0;
    std::function<void()> chain;
    chain = [&](){
        checkBaseThread();
        ++chainCount;
        std::printf("[chain] step=%d tid=%lu\n", chainCount, tid());
        if(chainCount < 3){
            baseLoop.runAfter(0.010, chain);
        }
    };
    baseLoop.runAfter(0.015, chain);

    // ---- 块 C：两个 sub loop 各装一个定时器 ----
    // 【P0-3】main 线程不能直接 io->runAfter(...)，必须先 runInLoop 投递；
    //   进入 lambda 之后，我们已经在 io 的 owner 线程里，才能 add。
    std::array<std::atomic<int>, 2> subFired;
    std::array<std::atomic<unsigned long>, 2> subOwnerTid;
    std::array<std::atomic<unsigned long>, 2> subCbTid;
    for(std::size_t i = 0; i < 2; ++i){
        subFired[i].store(0);
        subOwnerTid[i].store(0);
        subCbTid[i].store(0);
    }
    for(std::size_t i = 0; i < pool.loops().size() && i < 2; ++i){
        reactor::EventLoop* io = pool.loops()[i];
        io->runInLoop([io, i, &subFired, &subOwnerTid, &subCbTid](){
            subOwnerTid[i].store(tid());
            io->runAfter(0.050, [io, i, &subFired, &subOwnerTid, &subCbTid](){
                subFired[i].fetch_add(1);
                subCbTid[i].store(tid());
                std::printf("[sub%zu] fire epfd=%d tid=%lu\n", i, io->epfd(), tid());
            });
        });

        // io->runAfter(0.050, [io, i, &subFired, &subOwnerTid, &subCbTid](){
        //         subFired[i].fetch_add(1);
        //         subCbTid[i].store(tid());
        //         std::printf("[sub%zu] fire epfd=%d tid=%lu\n", i, io->epfd(), tid());
        // });   // 故意违规
    }

    // ---- 块 D：汇总 ----
    baseLoop.runAfter(runSeconds, [&](){
        checkBaseThread();

        const bool orderOk = (order.size() == 3 && order[0] == "10" &&
                              order[1] == "25" && order[2] == "40");
        const bool cancelPass = (cancelOk && !cancelAgain && canceledFired == 0);
        const bool tieOk = (tieOrder.size() == 2 && tieOrder[0] == "A" &&
                            tieOrder[1] == "B");
        const bool periodicOk = (periodicCount == 3);
        const bool chainOk = (chainCount == 3);
        const bool subOk = (subFired[0].load() == 1 && subFired[1].load() == 1 &&
                            subOwnerTid[0].load() != 0 &&
                            subOwnerTid[0].load() == subCbTid[0].load() &&
                            subOwnerTid[1].load() != 0 &&
                            subOwnerTid[1].load() == subCbTid[1].load());
        const bool threadOk = !wrongThread;

        if(!orderOk) ++failures;
        if(!cancelPass) ++failures;
        if(!tieOk) ++failures;
        if(!periodicOk) ++failures;
        if(!chainOk) ++failures;
        if(!subOk) ++failures;
        if(!threadOk) ++failures;

        std::printf("[case] order=%s cancel=%s tie=%s periodic=%s chain=%s "
                    "sub-loop=%s thread=%s\n",
                    orderOk ? "PASS" : "FAIL",
                    cancelPass ? "PASS" : "FAIL",
                    tieOk ? "PASS" : "FAIL",
                    periodicOk ? "PASS" : "FAIL",
                    chainOk ? "PASS" : "FAIL",
                    subOk ? "PASS" : "FAIL",
                    threadOk ? "PASS" : "FAIL");
        std::printf("[RESULT] %s\n", failures == 0 ? "PASS" : "FAIL");
        baseLoop.quit();
    });

    baseLoop.loop();
    pool.stop();
    return failures == 0 ? 0 : 1;
}
