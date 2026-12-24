// =============================================================================
// day16_heartbeat_client.cpp：两种模式共用一条 TCP 连接。
//
// 用法：./day16_heartbeat_client [host] [port] [intervalMs] [maxPings]
//   intervalMs > 0：每 intervalMs 发一次 "ping\n"，等 "pong\n"；
//                    maxPings = 0 表示一直发到被 Ctrl+C / 对端关闭。
//   intervalMs = 0：静默模式——连接后一个字节都不发，等服务端超时关闭，
//                    打印从连接到收到 FIN 的耗时（验收 BAD / 正常超时用）。
//
// 本文件组成：
//   A socket 小工具：连接 / 发满 / 收满 / 等关闭
//   B main：模式分发
// =============================================================================
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>

namespace {

using Clock = std::chrono::steady_clock;

long long elapsedMs(Clock::time_point start) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               Clock::now() - start).count();
}

int connectTo(const char* host, int port) {
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        std::perror("socket");
        return -1;
    }

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<std::uint16_t>(port));
    if (::inet_pton(AF_INET, host, &addr.sin_addr) != 1) {
        std::fprintf(stderr, "[client] bad host: %s\n", host);
        ::close(fd);
        return -1;
    }

    if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
        std::perror("connect");
        ::close(fd);
        return -1;
    }
    return fd;
}

bool sendAll(int fd, const char* data, std::size_t len) {
    std::size_t sent = 0;
    while (sent < len) {
        const ssize_t n = ::send(fd, data + sent, len - sent, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        sent += static_cast<std::size_t>(n);
    }
    return true;
}

bool recvExact(int fd, char* out, std::size_t len, int timeoutMs) {
    std::size_t got = 0;
    const auto deadline = Clock::now() + std::chrono::milliseconds(timeoutMs);

    while (got < len) {
        const auto now = Clock::now();
        if (now >= deadline) return false;

        const int remain = static_cast<int>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                deadline - now).count());

        pollfd pfd{};
        pfd.fd = fd;
        pfd.events = POLLIN;
        const int pr = ::poll(&pfd, 1, remain);
        if (pr == 0) return false;
        if (pr < 0) {
            if (errno == EINTR) continue;
            return false;
        }

        const ssize_t n = ::recv(fd, out + got, len - got, 0);
        if (n == 0) return false;
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        got += static_cast<std::size_t>(n);
    }
    return true;
}

bool waitForServerClose(int fd, int timeoutMs, long long& elapsed) {
    const auto start = Clock::now();
    const auto deadline = start + std::chrono::milliseconds(timeoutMs);

    for (;;) {
        const auto now = Clock::now();
        if (now >= deadline) return false;

        const int remain = static_cast<int>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                deadline - now).count());

        pollfd pfd{};
        pfd.fd = fd;
        pfd.events = POLLIN;
        const int pr = ::poll(&pfd, 1, remain);
        if (pr == 0) return false;
        if (pr < 0) {
            if (errno == EINTR) continue;
            return false;
        }

        char buf[256];
        const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n == 0) {
            elapsed = elapsedMs(start);
            return true;
        }
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        // 静默模式理论上收不到数据；真收到了也忽略，继续等 FIN。
    }
}

}  // namespace

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    std::signal(SIGPIPE, SIG_IGN);

    const char* host = (argc > 1) ? argv[1] : "127.0.0.1";
    const int port = (argc > 2) ? std::atoi(argv[2]) : 9400;
    const int intervalMs = (argc > 3) ? std::atoi(argv[3]) : 300;
    const int maxPings = (argc > 4) ? std::atoi(argv[4]) : 0;

    const int fd = connectTo(host, port);
    if (fd < 0) return 1;
    std::printf("[client] connected to %s:%d\n", host, port);

    if (intervalMs <= 0) {
        std::printf("[client] silent mode: no ping will be sent\n");
        long long elapsed = 0;
        if (waitForServerClose(fd, 30000, elapsed)) {
            std::printf("[client] server closed after %lldms\n", elapsed);
            ::close(fd);
            return 0;
        }
        std::fprintf(stderr, "[client] FAIL: server did not close within 30s\n");
        ::close(fd);
        return 1;
    }

    int pongs = 0;
    for (int i = 1; maxPings == 0 || i <= maxPings; ++i) {
        if (i > 1) {
            std::this_thread::sleep_for(std::chrono::milliseconds(intervalMs));
        }

        const auto t0 = Clock::now();
        if (!sendAll(fd, "ping\n", 5)) {
            std::fprintf(stderr, "[client] FAIL: send #%d failed (%s)\n",
                         i, std::strerror(errno));
            ::close(fd);
            return 1;
        }

        char reply[5] = {0};
        if (!recvExact(fd, reply, sizeof(reply), 1000)) {
            std::fprintf(stderr, "[client] FAIL: no pong for ping #%d\n", i);
            ::close(fd);
            return 1;
        }
        if (std::memcmp(reply, "pong\n", 5) != 0) {
            std::fprintf(stderr, "[client] FAIL: bad pong for ping #%d\n", i);
            ::close(fd);
            return 1;
        }

        ++pongs;
        const auto rttUs = std::chrono::duration_cast<std::chrono::microseconds>(
                               Clock::now() - t0).count();
        std::printf("[client] #%d ping -> pong rtt=%lldus\n",
                    i, static_cast<long long>(rttUs));
    }

    std::printf("[client] done: pings=%d pongs=%d\n", pongs, pongs);
    ::close(fd);
    return 0;
}
