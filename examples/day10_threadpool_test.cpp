#include "base/ThreadPool.h"

#include <chrono>
#include <cstdio>
#include <pthread.h>
#include <thread>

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

    return (wall < 1000) ? 0 : 1;
}