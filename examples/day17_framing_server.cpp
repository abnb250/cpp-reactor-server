// =============================================================================
// day17_framing_server.cpp：长度前缀 + TLV 的 echo 服务端（带 Day 16 心跳扫描）。
//
// 用法：./day17_framing_server [port] [ioThreads] [heartbeatSec] [runSeconds]
//   heartbeatSec > 0：超过该秒数没收到对端任何字节就关闭连接；
//   runSeconds > 0：到点 baseLoop.quit()，便于脚本收尾和打印 stats；0 = 常驻。
//
// 注意：这不是 Day 16 的裸文本 ping/pong 兼容服务端。心跳是 TLV Ping/Pong。
// =============================================================================
#include "net/EventLoop.h"
#include "net/TcpServer.h"

#include <chrono>
#include <csignal>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IOLBF, 0);   // 管道重定向时也按行 flush
    std::signal(SIGPIPE, SIG_IGN);

    const int port = (argc > 1) ? std::atoi(argv[1]) : 9417;
    const std::size_t ioThreads =
        (argc > 2) ? static_cast<std::size_t>(std::atoi(argv[2])) : 2;
    const double heartbeatSeconds = (argc > 3) ? std::atof(argv[3]) : 2.0;
    const int runSeconds = (argc > 4) ? std::atoi(argv[4]) : 0;
    // day18 补丁
    const std::size_t bizThreads =
    (argc > 5) ? static_cast<std::size_t>(std::atoi(argv[5])) : 2;

    reactor::EventLoop baseLoop;
    reactor::TcpServer server(&baseLoop, port, ioThreads, "frame17");
    server.setHeartbeatTimeout(heartbeatSeconds);
    server.setBusinessThreadCount(bizThreads);   // day18修改
    // Data 的 Value 原样返回。输入/输出都经过 encodeFrame，长度与 TLV 头由协议层补。
    server.setComputeCallback([](const std::string& req) { return req; });
    server.setConnectionCallback(
        [](const reactor::TcpServer::TcpConnectionPtr& conn) {
            std::printf("[conn] fd=%d %s peer=%s\n", conn->fd(),
                        conn->connected() ? "online" : "offline",
                        conn->peerAddrString().c_str());
        });

    // day18 顺手把启动日志补全，便于把服务端配置和客户端日志放一起存档：
    std::printf("[demo] port=%d io=%zu heartbeat=%.2fs biz=%zu framing=length-prefix+TLV\n",
            port, ioThreads, heartbeatSeconds, bizThreads);
    server.start();

    std::thread killer;
    if (runSeconds > 0) {
        killer = std::thread([&baseLoop, runSeconds] {
            std::this_thread::sleep_for(std::chrono::seconds(runSeconds));
            baseLoop.quit();
        });
    }

    baseLoop.loop();
    server.stop();   // 这里打印 [heartbeat] 与 [protocol] stats
    if (killer.joinable()) killer.join();
    return 0;
}
