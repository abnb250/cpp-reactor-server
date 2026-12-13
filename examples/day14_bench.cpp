// =============================================================================
// day14_bench.cpp：多连接、一发一收、统计 QPS / p50 / p90 / p99 的压测客户端。
//
// 本文件组成（自上而下 5 块）：
//   A 头文件与工具   —— socket / 时间 / 线程 / 字符串 / 向量
//   B 计时与协议     —— nowNs / makeLine（定长编号行）/ sendAll / readLine
//   C 连接           —— connectTo：阻塞 connect + TCP_NODELAY + 收发超时
//   D 单连接线程     —— 建连 → 等发令枪 → rounds 次 {发 → 收齐一行 → 计时 → 校验}
//   E 汇总           —— 合并延迟样本、算分位、判对错、打印
//
// 【设计意图】Day 9 的客户端证明"不串包"，但从头到尾没有时间；今天要数字。三条纪律：
//   1) 一发一收（不是流水线）：RTT 才有唯一含义，回包顺序也不参与判定；
//   2) 发令枪同时起跑：不让"先启动的连接"多跑几轮，污染 QPS 的分母；
//   3) 延迟样本在客户端本地取：send 之前到收齐整行之后，中间不含建连、不含校验。
// 【为什么不用 Python / 不用多进程】C++ 一条连接一根线程，没有 GIL、没有跨进程聚合；
//   瓶颈只剩内核和服务器，正好是我们要量的东西。
// =============================================================================
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

// ---- 块 B1：计时 ----
static long long nowNs(){
    using namespace std::chrono;
    return duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count();
}

// ---- 块 B2：消息工厂 ----
// 作用：拼一条 "cNN-#NNNNNN:<payload 个 'x'>\n"，长度恒定 = 10 + payload + 1。
// 【设计意图】编号定宽、填充定长：客户端才能按字节比对，服务端也才能被"定长"公平压。
static std::string makeLine(int connId, int seq, int payload){
    char head[32];
    std::snprintf(head, sizeof(head), "c%02d-#%06d:", connId, seq);
    std::string line(head);
    line.append(static_cast<std::size_t>(payload), 'x');
    line.push_back('\n');
    return line;
}

// ---- 块 B3：sendAll ----
// 作用：循环 send 直到 n 字节全部交给内核。
// 【常见坑】send 返回值 < len 是常态，不循环就是"偶发半条"的根源 —— 那是客户端自己的 bug。
static bool sendAll(int fd, const char* p, std::size_t n){
    while(n > 0){
        const ssize_t w = ::send(fd, p, n, MSG_NOSIGNAL);
        if(w > 0){
            p += w;
            n -= static_cast<std::size_t>(w);
            continue;
        }
        if(w < 0 && errno == EINTR) continue;
        return false;
    }
    return true;
}

// ---- 块 B4：readLine ----
// 作用：从 fd 读数据追加到 inbuf，直到凑出一个 '\n'，取出整行并从 inbuf 里删掉。
static bool readLine(int fd, std::string& inbuf, std::string& line){
    for(;;){
        const std::size_t pos = inbuf.find('\n');
        if(pos != std::string::npos){
            line.assign(inbuf, 0, pos + 1);
            inbuf.erase(0, pos + 1);
            return true;
        }
        char tmp[8192];
        const ssize_t n = ::recv(fd, tmp, sizeof(tmp), 0);
        if(n > 0){
            inbuf.append(tmp, static_cast<std::size_t>(n));
            continue;
        }
        if(n == 0) return false;               // 服务端发了 FIN
        if(errno == EINTR) continue;
        return false;                          // 超时（SO_RCVTIMEO）或真错误
    }
}

// ---- 块 C：连接 ----
static int connectTo(int port, int timeoutMs){
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if(fd < 0) return -1;

    timeval tv{timeoutMs / 1000, (timeoutMs % 1000) * 1000};
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    // 【常见坑】本机环回也受 Nagle 影响：40 字节的小包可能被攒到 40ms 才发，
    //   你测出来的"RTT"其实是 Nagle 的延迟，不是服务器的。
    int one = 1;
    ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port   = htons(static_cast<std::uint16_t>(port));
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    if(::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0){
        ::close(fd);
        return -1;
    }
    return fd;
}

// ---- 块 D：单连接结果 ----
struct ConnStat{
    int ok = 0;
    int mismatch = 0;
    int failed = 0;
    int firstBadSeq = -1;
    std::vector<long long> latNs;   // 每条成功往返的延迟（纳秒）
    long long endNs = 0;            // 这条连接最后一次收完的时刻
};

int main(int argc, char** argv){
    const int port      = (argc > 1) ? std::atoi(argv[1]) : 8888;
    const int conns     = (argc > 2) ? std::atoi(argv[2]) : 8;
    const int rounds    = (argc > 3) ? std::atoi(argv[3]) : 300;
    const int payload   = (argc > 4) ? std::atoi(argv[4]) : 64;
    const int timeoutMs = (argc > 5) ? std::atoi(argv[5]) : 5000;

    if(conns <= 0 || conns > 1024){ std::printf("[bench] bad conns\n"); return 2; }
    if(rounds <= 0){ std::printf("[bench] bad rounds\n"); return 2; }

    std::printf("[bench] port=%d conns=%d rounds=%d payload=%d timeout=%dms\n",
                port, conns, rounds, payload, timeoutMs);

    // ---- 发令枪 ----
    std::atomic<int>  ready{0};
    std::atomic<bool> go{false};
    std::vector<ConnStat> stats(static_cast<std::size_t>(conns));

    std::vector<std::thread> threads;
    threads.reserve(static_cast<std::size_t>(conns));

    for(int id = 0; id < conns; ++id){
        threads.emplace_back([&, id]{
            ConnStat& st = stats[static_cast<std::size_t>(id)];

            // 建连放在发令枪之前：QPS 的分母里不该有三次握手。
            const int fd = connectTo(port, timeoutMs);
            if(fd < 0){
                st.failed = rounds;
                ready.fetch_add(1);
                return;
            }

            std::string inbuf;   // 自己攒行：一次 recv 可能拿到半行，也可能拿到几行
            std::string line;

            ready.fetch_add(1);
            while(!go.load(std::memory_order_acquire)) std::this_thread::yield();

            for(int seq = 1; seq <= rounds; ++seq){
                const std::string req = makeLine(id, seq, payload);

                const long long t0 = nowNs();
                if(!sendAll(fd, req.data(), req.size())){
                    st.failed += (rounds - seq + 1);
                    break;
                }
                if(!readLine(fd, inbuf, line)){
                    st.failed += (rounds - seq + 1);
                    break;
                }
                const long long t1 = nowNs();

                if(line == req){
                    ++st.ok;
                    st.latNs.push_back(t1 - t0);
                }else{
                    ++st.mismatch;
                    if(st.firstBadSeq < 0){
                        st.firstBadSeq = seq;
                        // 【常见坑】多线程 printf 可能交错，一行只调一次，别拆成好几次。
                        std::printf("[bench] conn %02d first mismatch at #%06d (got %zu bytes)\n",
                                    id, seq, line.size());
                    }
                }
                st.endNs = t1;
            }

            ::close(fd);
        });
    }

    // ---- 等全部建连（最多 5 秒），然后发令 ----
    const long long waitDeadline = nowNs() + 5LL * 1000 * 1000 * 1000;
    while(ready.load() < conns && nowNs() < waitDeadline){
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    if(ready.load() < conns){
        std::printf("[bench] only %d/%d connected, abort\n", ready.load(), conns);
        go.store(true);
        for(auto& t : threads) t.join();
        return 2;
    }

    const long long tStart = nowNs();
    go.store(true, std::memory_order_release);

    for(auto& t : threads) t.join();

    // ---- 块 E：汇总 ----
    long long ok = 0, mismatch = 0, failed = 0;
    long long lastNs = 0;
    std::vector<long long> lat;
    lat.reserve(static_cast<std::size_t>(conns) * static_cast<std::size_t>(rounds));

    for(int i = 0; i < conns; ++i){
        const ConnStat& st = stats[static_cast<std::size_t>(i)];
        ok += st.ok; mismatch += st.mismatch; failed += st.failed;
        lat.insert(lat.end(), st.latNs.begin(), st.latNs.end());
        if(st.endNs > lastNs) lastNs = st.endNs;
        if(st.mismatch || st.failed){
            std::printf("[bench] conn %02d ok=%d mismatch=%d failed=%d firstBadSeq=%d\n",
                        i, st.ok, st.mismatch, st.failed, st.firstBadSeq);
        }
    }

    // 墙钟只算"发令 → 最后一条收完"：用各连接最后一次收到的时刻，比 join 返回更准。
    const long long wallNs = (lastNs > tStart) ? (lastNs - tStart) : 1;
    const double wallSec = static_cast<double>(wallNs) / 1e9;

    // 分位数：先排序，取 (n-1)*p 位置的样本。不插值 —— 够用，且好解释。
    std::sort(lat.begin(), lat.end());
    auto pct = [&lat](double p) -> double {
        if(lat.empty()) return 0.0;
        const std::size_t idx = static_cast<std::size_t>((lat.size() - 1) * p);
        return static_cast<double>(lat[idx]) / 1e6;   // ns → ms
    };
    const double maxMs = lat.empty() ? 0.0 : static_cast<double>(lat.back()) / 1e6;
    const double qps = (wallSec > 0.0) ? (static_cast<double>(ok) / wallSec) : 0.0;

    std::printf("[bench] requests=%lld ok=%lld mismatch=%lld failed=%lld\n",
                static_cast<long long>(conns) * rounds, ok, mismatch, failed);
    std::printf("[bench] wall=%.3fs qps=%.0f p50=%.2fms p90=%.2fms p99=%.2fms max=%.2fms\n",
                wallSec, qps, pct(0.50), pct(0.90), pct(0.99), maxMs);

    // 【自查】Little's law：一发一收时，在飞请求数恒等于连接数。
    if(!lat.empty()){
        std::printf("[bench] little: qps x p50 = %.1f (expect ~%d, 偏差大说明测量口径有问题)\n",
                    qps * (pct(0.50) / 1000.0), conns);
    }

    const bool pass = (mismatch == 0 && failed == 0 &&
                       ok == static_cast<long long>(conns) * rounds);
    std::printf("[bench] RESULT %s\n", pass ? "PASS" : "FAIL");
    return pass ? 0 : 1;
}
