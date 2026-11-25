#include "base/ThreadPool.h"

#include <chrono>
#include <cstdio>
#include <pthread.h>
#include <thread>
#include <atomic>
#include <stdexcept>
#include <vector>

static long long nowMs(){
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

int main(){
    reactor::ThreadPool pool(3, "day10");
    pool.start();

    const long long t0 = nowMs();
    for(int i = 0; i < 8; ++i){
        const bool ok = pool.enqueue([i]{
            std::this_thread::sleep_for(std::chrono::milliseconds(200));

            std::printf("[B] task %02d on pthread=%lu\n", i,
                        static_cast<unsigned long>(::pthread_self()));
        });
        if(!ok) std::printf("[B] task %02d rejected\n", i);
    }
    pool.stop();
    const long long wall = nowMs() - t0;
    std::printf("[B] 8 x 200ms on 3 threads: wall=%lldms\n", wall);

    long long counterFinal = 0;
    {
        reactor::ThreadPool bulk(3, "bulk");
        bulk.start();
        const long long c0 = nowMs();
        std::atomic<long long> counter{0};
        for(int i = 0; i < 100000; ++i){
            bulk.enqueue(
                [&counter]{
                    counter.fetch_add(1, std::memory_order_relaxed);
                }
            );
        }
        bulk.stop();
        counterFinal = counter.load();
        std::printf("[C] counter=%lld expect=100000 wall=%lldms\n",
                    counterFinal, nowMs() - c0);
    }

    const bool afterStop = pool.enqueue(
        []{
            std::printf("[D] BUG: ran after stop\n");
        }
    );
    std::printf("[D] enqueue after stop -> %s\n",
                afterStop ? "accepted(BUG)" : "rejectd");
    
    {
        reactor::ThreadPool fault(2, "fault");
        fault.start();
        fault.enqueue(
            []{
                throw std::runtime_error("boom from task");
            }
        );
        std::atomic<int> after{0};
        fault.enqueue(
            [&after]{
                ++after;
            }
        );
        fault.stop();
        std::printf("[E] task after throw ran=%d\n", after.load());
    }

    {
        reactor::ThreadPool chain(1, "chain");
        chain.start();
        std::atomic<int> chained{0};
        chain.enqueue(
            [&chain, &chained]{
                chain.enqueue([&chained]{++chained;});
            }
        );
        for(int i = 0; i < 1000 && chained.load() == 0; ++i){
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        chain.stop();
        std::printf("[G] chained=%d\n", chained.load());
    }

    {
        reactor::ThreadPool calc(2, "calc");
        calc.start();

        auto sum = calc.submit([](int a, int b) {return a + b; }, 20, 22);
        auto bad = calc.submit([]() -> int {throw std::runtime_error("calc failed"); });

        std::printf("[F] 20+22=%d\n", sum.get());
        try{
            (void)bad.get();
            std::printf("[F] BUG: exception was swallowed\n");
        }
        catch(const std::exception& e){
            std::printf("[F] future rethrew: %s\n", e.what());
        }

        calc.stop();
    }

    {
        reactor::ThreadPool perf(4, "perf");
        perf.start();
        const long long p0 = nowMs();
        std::vector<std::future<int>> futs;
        futs.reserve(100000);
        for (int i = 0; i < 100000; ++i) futs.push_back(perf.submit([i] {return i;}));
        long long sumAll = 0;
        for(auto& f: futs) sumAll += f.get();
        perf.stop();
        std::printf("[H] submit 100k, sum=%lld(expect 4999950000), wall=%lld\n",
                    sumAll, nowMs() - p0);
    }

    return (wall < 1000 && counterFinal == 100000 && !afterStop) ? 0 : 1;
}