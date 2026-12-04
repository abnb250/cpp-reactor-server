// =============================================================================
// day12_echo_server.cpp：多线程 echo——base 线程 accept，N 个 sub 线程各管一批连接。
//
// 本文件组成（自上而下 4 块）：
//   A 头文件与参数  —— port / io 线程数
//   B 装配          —— EventLoop + TcpServer
//   C 业务回调      —— 上线/下线打印；收到什么回什么（echo）
//   D 启动          —— start + loop（Ctrl+C 结束）
//
// 【设计意图】Day 9 的 echo_reactor 是单线程版，保留不动；
//   今天这个程序用同一套 Buffer/TcpConnection，只是把执行线程换成了池。
//   对比两者的回调代码：几乎一样 —— 因为"业务不认识线程"，这正是封装成功的证据。
// =============================================================================
#include "base/Buffer.h"
#include "net/EventLoop.h"
#include "net/TcpServer.h"

#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <string>

int main(int argc, char** argv){

    std::setvbuf(stdout, nullptr, _IOLBF, 0);   // 管道下也按行刷新，便于 tee / grep
    
    // 【常见坑】对端先关时 send 会触发 SIGPIPE，不忽略就直接杀进程。
    std::signal(SIGPIPE, SIG_IGN);

    const int port = (argc > 1) ? std::atoi(argv[1]) : 8888;
    const std::size_t ioThreads = (argc > 2) ? static_cast<std::size_t>(std::atoi(argv[2])) : 3;

    reactor::EventLoop baseLoop;
    reactor::TcpServer server(&baseLoop, port, ioThreads, "echo");

    // ---- 块 C1：连接状态 ----
    server.setConnectionCallback([](const reactor::TcpServer::TcpConnectionPtr& conn){
        std::printf("[biz ] fd=%d %s peer=%s\n", conn->fd(),
                    conn->connected() ? "online" : "offline",
                    conn->peerAddrString().c_str());
    });

    // ---- 块 C2：业务 ----
    // 【面试考点】这个回调运行在连接所属的 sub 线程里，所以 c->send() 是"本线程操作本连接"，
    //   不需要任何锁 —— 这就是"一条连接只属于一个 loop"换来的红利。
    server.setMessageCallback([](const reactor::TcpServer::TcpConnectionPtr& conn,
                                 reactor::Buffer* buf){
        std::string msg(buf->peek(), buf->readableBytes());
        buf->retrieveAll();                 // 先取走，再回写：避免自引用同一块缓冲区
        conn->send(msg);
    });

    // ---- 块 D：启动 ----
    server.start();
    // std::thread([&]{
    //     std::this_thread::sleep_for(std::chrono::milliseconds(500));
    //     baseLoop.quit();          // 注意：这是从"非 owner 线程"调 quit → 会踹门
    // }).detach();
    baseLoop.loop();

    server.stop();
    return 0;
}
