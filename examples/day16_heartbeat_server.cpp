// =============================================================================
// day16_heartbeat_server.cpp：带心跳超时的 echo 服务端。
//
// 用法：./day16_heartbeat_server [port] [ioThreads] [heartbeatSec] [runSeconds]
//   heartbeatSec > 0：超过该秒数没收到对端字节就关闭连接；
//   heartbeatSec = 0：只回 pong，不做空闲超时（对比用）。
//   runSeconds > 0：到点自动 quit（脚本化验收用）；0 = 一直跑。
//
// 本文件组成：
//   A 参数与信号
//   B 装配：TcpServer + 心跳配置 + echo 业务
//   C 启动 / 自杀计时器 / 收尾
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
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    std::signal(SIGPIPE, SIG_IGN);

    const int port = (argc > 1) ? std::atoi(argv[1]) : 9400;
    const std::size_t ioThreads =
        (argc > 2) ? static_cast<std::size_t>(std::atoi(argv[2])) : 2;
    const double heartbeatSeconds = (argc > 3) ? std::atof(argv[3]) : 2.0;
    const int runSeconds = (argc > 4) ? std::atoi(argv[4]) : 0;

    reactor::EventLoop baseLoop;
    reactor::TcpServer server(&baseLoop, port, ioThreads, "hb16");

    // 【P1-2】必须在 start() 之前配置。
    server.setHeartbeatTimeout(heartbeatSeconds);
    server.setBusinessThreadCount(0);
    server.setComputeCallback([](const std::string& req) {
        return req;   // 非 ping 消息原样回显，证明业务不受影响
    });
    server.setConnectionCallback(
        [](const reactor::TcpServer::TcpConnectionPtr& conn) {
            std::printf("[conn] fd=%d %s peer=%s\n", conn->fd(),
                        conn->connected() ? "online" : "offline",
                        conn->peerAddrString().c_str());
        });

    std::printf("[demo] port=%d io=%zu heartbeat=%.2fs (0=off)\n",
                port, ioThreads, heartbeatSeconds);

    server.start();

    std::thread killer;
    if (runSeconds > 0) {
        killer = std::thread([&baseLoop, runSeconds] {
            std::this_thread::sleep_for(std::chrono::seconds(runSeconds));
            baseLoop.quit();
        });
    }

    baseLoop.loop();
    server.stop();   // 心跳统计在这里打印
    if (killer.joinable()) killer.join();
    return 0;
}
