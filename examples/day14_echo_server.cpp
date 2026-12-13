// =============================================================================
// day14_echo_server.cpp：业务线程池版 echo —— "算"在哪根线程上，由一个参数决定。
//
// 用法：./day14_echo_server [port] [ioThreads] [bizThreads] [bizDelayUs] [runSeconds]
//   ioThreads   sub Reactor 线程数（Day 11–13 的产物）
//   bizThreads  业务池大小；0 = 不开池，业务留在 io 线程（Day 13 行为，对照组）
//   bizDelayUs  每条业务的模拟耗时（usleep 型：模拟查库 / 加密 / 下游 RPC 这类"等"）
//   runSeconds  >0 时到点自己 quit（脚本化压测用）；0 = 一直跑到 Ctrl+C
//
// 本文件组成（自上而下 3 块）：
//   A 头文件与参数
//   B 装配：EventLoop + TcpServer + 业务回调（纯函数：字节进、字节出）
//   C 启动 / 可选的自杀计时器 / 收尾（stop 里会打印统计）
//
// 【设计意图】业务回调里没有 socket、没有 TcpConnection、没有 EventLoop，只认识 std::string。
//   因为这个函数会在池线程里跑，而池线程不许碰连接对象。
//   把它从 io 线程搬到池里，业务代码一行都不用改 —— 这就是"职责分离"的收益。
// =============================================================================
#include "net/EventLoop.h"
#include "net/TcpServer.h"

#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <pthread.h>
#include <string>
#include <thread>

static unsigned long tid(){
    return static_cast<unsigned long>(::pthread_self());
}

int main(int argc, char** argv){
    std::setvbuf(stdout, nullptr, _IOLBF, 0);   // 管道下也按行刷新，便于 tee / grep

    // 【常见坑】对端先关时 send 会触发 SIGPIPE，不忽略就直接杀进程。
    std::signal(SIGPIPE, SIG_IGN);

    const int port        = (argc > 1) ? std::atoi(argv[1]) : 8888;
    const std::size_t ioThreads  = (argc > 2) ? static_cast<std::size_t>(std::atoi(argv[2])) : 2;
    const std::size_t bizThreads = (argc > 3) ? static_cast<std::size_t>(std::atoi(argv[3])) : 0;
    const int bizDelayUs  = (argc > 4) ? std::atoi(argv[4]) : 0;
    const int runSeconds  = (argc > 5) ? std::atoi(argv[5]) : 0;

    reactor::EventLoop baseLoop;
    reactor::TcpServer server(&baseLoop, port, ioThreads, "echo14");

    // ---- 块 B0：池配置（必须在 start() 之前）----
    server.setBusinessThreadCount(bizThreads);

    // ---- 块 B1：业务 = 纯函数 ----
    // 【面试考点】这个 lambda 里出现的东西只有 req、局部变量、以及"打印一次 tid"。
    //   没有 conn / buf / loop —— 想碰也碰不到，因为签名里根本没给。
    server.setComputeCallback([bizDelayUs](const std::string& req){
        // 每根线程只打一次：用来证明"算"到底落在哪根线程上（1.3 的判据就靠这一行）。
        static thread_local bool printed = false;
        if(!printed){
            printed = true;
            std::printf("[compute] first call on tid=%lu\n", tid());
        }

        if(bizDelayUs > 0){
            // 用"睡"模拟等待型业务：不占 CPU，占并发额度。
            std::this_thread::sleep_for(std::chrono::microseconds(bizDelayUs));
        }

        return req;   // echo：算出来的结果就是原样
    });

    // ---- 块 B2：连接状态（峰值、上下线都在服务端日志里，方便和客户端对数）----
    server.setConnectionCallback([](const reactor::TcpServer::TcpConnectionPtr& conn){
        std::printf("[biz ] fd=%d %s peer=%s\n", conn->fd(),
                    conn->connected() ? "online" : "offline",
                    conn->peerAddrString().c_str());
    });

    // ---- 块 C：启动 ----
    server.start();

    // 可选的自杀计时器：只给脚本化压测用，手动跑就传 0。
    std::thread killer;
    if(runSeconds > 0){
        killer = std::thread([&baseLoop, runSeconds]{
            std::this_thread::sleep_for(std::chrono::seconds(runSeconds));
            // 【跨线程 quit】Day 13 已经保证它会把 base loop 从 epoll_wait(-1) 里踹醒。
            baseLoop.quit();
        });
    }

    baseLoop.loop();

    // stop 会依次停接入、排空业务池、清表、quit + join —— 统计数字就在这之后打印。
    server.stop();

    if(killer.joinable()) killer.join();
    return 0;
}
