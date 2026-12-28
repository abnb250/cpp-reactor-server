#include "net/TcpServer.h"

#include "net/EventLoop.h"
#include "net/Protocol.h"
#include "base/ThreadPool.h"

#include <arpa/inet.h>
#include <pthread.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstring>
#include <utility>
#include <vector>

namespace reactor{

static unsigned long currentTid(){
    return static_cast<unsigned long>(::pthread_self());
}

static std::string peerToString(const sockaddr_in& peer){
    char ip[INET_ADDRSTRLEN];
    ::inet_ntop(AF_INET, &peer.sin_addr, ip, sizeof(ip));
    return std::string(ip) + ":" + std::to_string(ntohs(peer.sin_port));
}

TcpServer::TcpServer(EventLoop* baseLoop, int port, std::size_t threadNum, std::string name)
    : baseLoop_(baseLoop),
      port_(port),
      name_(name.empty() ? std::string("server") : std::move(name)),
      acceptor_(baseLoop, port),
      pool_(baseLoop, name_ + "-io", threadNum){

    acceptor_.setNewConnectionCallback(
        [this](int connfd, sockaddr_in& peer){
            onNewConnection(connfd, peer);
        }
    );
}

TcpServer::~TcpServer(){
    stop();
}

void TcpServer::setMessageCallback(MessageCallback cb){
    messageCallback_ = std::move(cb);
}

void TcpServer::setConnectionCallback(ConnectionCallback cb){
    connectionCallback_ = std::move(cb);
}

//
void TcpServer::setComputeCallback(ComputeCallback cb){
    computeCallback_ = std::move(cb);
}

//
void TcpServer::setBusinessThreadCount(std::size_t n){
    if(started_){
        std::fprintf(stderr, "[server:%s] WARN: setBusinessThreadCount() must before start()",
                    name_.c_str());
    }
    bizThreadNum_ = n;
}

// day16 新增
void TcpServer::setHeartbeatTimeout(double timeoutSeconds){
    // 【常见坑】start() 之后扫描器已经在别的线程读这个值，再改就是数据竞争。
    //   所以这里不是"警告后照样写"，而是"警告后直接拒绝"
    if(started_){
        std::fprintf(stderr,
            "[server:%s] WARN: setHeartbeatTimeout() 必须在 start() 之前，已忽略\n",
            name_.c_str());
        return;
    }
    if(timeoutSeconds < 0.0) timeoutSeconds = 0.0;
    heartbeatTimeout_ = timeoutSeconds;
}

//
void TcpServer::start(){
    if(started_) return;
    started_ = true;

    // 业务池
    if(bizThreadNum_ >0){
        bizPool_ = std::make_unique<ThreadPool>(bizThreadNum_, name_ + "-biz");
        bizPool_->start();
        std::printf("[server:%s] business pool started: threads=%zu\n",
                    name_.c_str(), bizThreadNum_);
        if(!computeCallback_){
            std::fprintf(stderr,
                "[server:%s] WARN: 开了池但没有 setComputeCallback()，"
                "消息会走 messageCallback_，池会空转\n", name_.c_str());
        }
    }
    else if(computeCallback_){
        std::printf("[server:%s] business pool OFF: 业务在 io 线程里算（对照组）\n",
                    name_.c_str());
    }

    // io池
    pool_.start(
        [this](EventLoop* io){
            std::printf("[io] ready epfd=%d, tid=%lu\n", io->epfd(), currentTid());
        }
    );

    //为io建空表
    for(EventLoop* io : pool_.loops()){
        connMaps_.emplace(io, ConnectionMap());
    }
    if(connMaps_.empty()){
        connMaps_.emplace(baseLoop_, ConnectionMap());
    }

    // day16新增，装心跳扫描器
    // 放在建表之后、listen 之前：
    //   1) 每个 loop 一个周期项，周期项里只扫自己的连接表；
    //   2) 用 runInLoop 注册，因为 runEvery 只能在 owner 线程调用；
    //   3) 任务先入队，listen 后的建连接任务排在其后（FIFO）。
    if(heartbeatTimeout_ > 0.0){
        double check = heartbeatTimeout_ / 4;
        if(check > 1.0) check = 1.0;
        if(check < 0.05) check = 0.05;

        for(auto& kv : connMaps_){
            EventLoop* io = kv.first;
            io->runInLoop([this, io, check](){
                io->runEvery(check, [io, this]() {onHeartbeatTimer(io); });
            });
        }

        std::printf("[server:%s] heartbeat: timeout=%.2fs check=%.2fs\n",
                    name_.c_str(), heartbeatTimeout_, check);
    }

    // 开始接入
    acceptor_.listen();
    std::printf("[server:%s] listening on %d io=%zu biz=%zu listnfd=%d\n",
                name_.c_str(), port_, pool_.threadCount(), bizThreadNum_, acceptor_.listenfd());
}

// day16 新增，扫描回调，今天的核心20行
void TcpServer::onHeartbeatTimer(EventLoop* ioLoop){
    // 【P0】和这条连接的所有读写、关闭在同一个线程里，所以读 lastActiveTime_ 不用锁。
    ioLoop->assertInLoopThread();

    auto tableIt = connMaps_.find(ioLoop);
    if(tableIt == connMaps_.end()) return;       // 表还没建好 / 已经清掉

    const auto now = TcpConnection::Clock::now();
    const auto timeout = std::chrono::duration_cast<TcpConnection::Clock::duration>(
            std::chrono::duration<double>(heartbeatTimeout_));
    const auto deadline = now - timeout;

    // 【P0】先收集，后关闭。原因见小节三：shutdown 会触发 close 回调把当前项 erase。
    std::vector<TcpConnectionPtr> victims;

    for(const auto& kv : tableIt->second){
        const TcpConnectionPtr& conn = kv.second;
        if(conn->connected() && conn->lastActiveTime() <= deadline){
            victims.push_back(conn);
            // 临时反例：边遍历边erase：
            // conn->shutdown();   // closeCallback_ 会 erase 当前 map 节点
        }
    }

    for(const auto& conn : victims){
        // 收集之后到关闭之前，可能被上层回调先关了；再判一次 connected。
        if(!conn->connected()) continue;
        heartbeatTimeouts_.fetch_add(1, std::memory_order_relaxed);
        const double idle =
            std::chrono::duration<double>(now - conn->lastActiveTime()).count();
        std::printf("[heartbeat] idle timeout fd=%d peer=%s idle=%.2fs tid=%lu\n",
                    conn->fd(), conn->peerAddrString().c_str(), idle, currentTid());
        
        // 【P0-5】走正常关闭：shutdown → handleClose → DEL → close → closeCallback。
        conn->shutdown();
    }
}

// change  base线程
void TcpServer::onNewConnection(int connfd, const sockaddr_in& peer){
    EventLoop* ioLoop = pool_.getNextLoop();

    std::printf("[accept] fd=%d peer=%s -> epfd=%d tid=%lu\n",
                connfd, peerToString(peer).c_str(), ioLoop->epfd(), currentTid());
    
    ioLoop->runInLoop(
        [this, ioLoop, connfd, peer](){
            createConnectionInLoop(ioLoop, connfd, peer);
        }
    );
}

//  change  io线程
void TcpServer::createConnectionInLoop(EventLoop* ioLoop, int connfd, const sockaddr_in& peer){
    ioLoop->assertInLoopThread();

    auto tableIt = connMaps_.find(ioLoop);
    if(tableIt == connMaps_.end()){
        std::fprintf(stderr, "[server:%s] no conn table for epfd=%d, drop fd=%d\n",
                    name_.c_str(), ioLoop->epfd(), connfd);
        ::close(connfd);
        return;
    }

    // 造对象+入表
    ConnectionMap& conns = tableIt->second;
    TcpConnectionPtr conn = TcpConnection::create(ioLoop, connfd, peer);
    conns[connfd] = conn;

    // 挂"管道入口"
    conn->setMessageCallback(
        [this, ioLoop](const TcpConnectionPtr& c, Buffer* buf){
            onMessage(ioLoop, c, buf);
        }
    );

    // 关闭回调
    conn->setCloseCallback(
        [this, ioLoop](const TcpConnectionPtr& c){
            auto it = connMaps_.find(ioLoop);
            if(it != connMaps_.end()){
                it->second.erase(c->fd());
            }
            activeConns_.fetch_sub(1, std::memory_order_relaxed);
            std::printf("[conn] closed df=%d epfd=%d tid=%lu\n",
                        c->fd(), ioLoop->epfd(), currentTid());
            if(connectionCallback_) connectionCallback_(c);
        }
    );

    // 注册读事件
    conn->connectEstablished();

    // ---- 临时反例：每个连接只挂一次 runAfter，之后不重置 ----
    // if (heartbeatTimeout_ > 0.0) {
    //     std::weak_ptr<TcpConnection> weakConn = conn;
    //     ioLoop->runAfter(heartbeatTimeout_, [weakConn]() {
    //         if (auto c = weakConn.lock()) c->shutdown();
    //     });
    // }

    // 计数
    const int now = activeConns_.fetch_add(1, std::memory_order_relaxed) + 1;
    int prevPeak = peakConns_.load(std::memory_order_relaxed);
    while(now > prevPeak && 
        !peakConns_.compare_exchange_weak(prevPeak, now, std::memory_order_relaxed)){}

    std::printf("[conn] created fd=%d epfd=%d tid=%lu peer=%s\n",
                connfd, ioLoop->epfd(), currentTid(), conn->peerAddrString().c_str());

    if(connectionCallback_) connectionCallback_(conn);
}

// day17 change 只做拆帧和TLV分派
// ---- 【P0-2】【P0-5】块 G：onMessage —— 先拆帧，再按 TLV 分派；控制面不进池 ----
void TcpServer::onMessage(EventLoop* ioLoop, const TcpConnectionPtr& conn, Buffer* buf) {
    // ---- G0：帧循环。一次 recv 可能有多帧；拆到 NeedMore / 错误 / 连接没了才退出 ----
    while (conn->connected() && buf->readableBytes() > 0) {
        const protocol::DecodeResult msg = protocol::decodeFrame(*buf);

        // 【P0-2】不完整不是错误：一个字节都不动，等下一次 EPOLLIN 再进来。
        if (msg.status == protocol::DecodeStatus::kNeedMore) return;

        // 【P0-6】遇到坏长度/坏 TLV：记一笔、写日志、走正常关闭路径，直接 return。
        //   不在 io 线程 throw，不直接 ::close(fd)，也不试图跳过坏帧找下一帧。
        if (msg.status == protocol::DecodeStatus::kProtocolError) {
            protocolErrors_.fetch_add(1, std::memory_order_relaxed);
            std::fprintf(stderr,
                "[protocol] reject fd=%d peer=%s reason=%s buffered=%zu\n",
                conn->fd(), conn->peerAddrString().c_str(),
                msg.error.c_str(), buf->readableBytes());
            conn->shutdown();   // shutdown → handleClose → remove/close/closeCallback
            return;
        }

        // 到这里一帧已经完整通过结构校验，且已从 buf 消费。
        framesReceived_.fetch_add(1, std::memory_order_relaxed);

        // ---- G1：帧内每个 TLV 依次分派 ----
        for (const protocol::Tlv& field : msg.fields) {
            if (!conn->connected()) return;

            // ---- 【P0-5】控制面：Ping 在 io 线程立即回 Pong，绝不进业务池 ----
            if (field.type == protocol::kTypePing) {
                heartbeatPings_.fetch_add(1, std::memory_order_relaxed);
                std::string wire;
                const std::vector<protocol::Tlv> reply{
                    protocol::Tlv{protocol::kTypePong, {}}};
                if (!protocol::encodeFrame(reply, wire)) {
                    // 常量 Pong 不可能超限；真发生说明 encodeFrame 被改坏了。
                    std::fprintf(stderr, "[protocol] failed to encode pong fd=%d\n",
                                 conn->fd());
                    return;
                }
                conn->send(wire);   // 仍在 owner 线程；输出缓冲/EPOLLOUT 由 TcpConnection 管
                continue;
            }

            // Pong（服务端收到通常是协议误用）、未知 Type：忽略语义，但不报错。
            if (field.type != protocol::kTypeData) continue;

            // 【P0-5】没有业务计算回调：合法的 Data 没人消费，就到此为止。
            //   旧 messageCallback_ 不认识帧，今天不调用它来“兜底”。
            if (!computeCallback_) continue;

            // ---- G2：搬 —— 只把 Data 的 Value 拷成值，后续绝不持有 Buffer / msg ----
            std::string req = field.value;
            msgReceived_.fetch_add(1, std::memory_order_relaxed);

            // ---- G3：无业务池（Day 13/14 对照组）——在 io 线程就地算 ----
            if (!bizPool_) {
                std::string resp = computeCallback_(req);
                std::string wire;
                const std::vector<protocol::Tlv> reply{
                    protocol::Tlv{protocol::kTypeData, resp}};
                if (!protocol::encodeFrame(reply, wire)) {
                    // 业务把响应撑爆了：不能发半截裸数据。记一行，丢弃这个响应。
                    std::fprintf(stderr,
                        "[protocol] response too large fd=%d bytes=%zu\n",
                        conn->fd(), resp.size());
                    continue;
                }
                if (conn->connected()) conn->send(wire);
                msgSent_.fetch_add(1, std::memory_order_relaxed);
                continue;
            }

            // ---- 【P0-5】G4：算 —— 只捕获值、weak_ptr、ioLoop；回投后才碰连接 ----
            std::weak_ptr<TcpConnection> weakConn = conn;
            const bool accepted = bizPool_->enqueue(
                [this, ioLoop, weakConn, req = std::move(req)]() mutable {
                    std::string resp = computeCallback_(req);
                    std::string wire;
                    const std::vector<protocol::Tlv> reply{
                        protocol::Tlv{protocol::kTypeData, resp}};
                    if (!protocol::encodeFrame(reply, wire)) {
                        // 在池线程里不能抛异常、不能碰 conn；只报告并丢弃响应。
                        std::fprintf(stderr,
                            "[protocol] response too large, drop response bytes=%zu\n",
                            resp.size());
                        return;
                    }
                    ioLoop->runInLoop([this, weakConn, wire = std::move(wire)]() {
                        if (auto c = weakConn.lock()) {
                            if (c->connected()) c->send(wire);
                            msgSent_.fetch_add(1, std::memory_order_relaxed);
                        }
                        // 锁不到 = 连接已关（可能被心跳踢了），响应丢弃，正确。
                    });
                });

            if (!accepted) {
                // 只有关停期池会拒收，和 Day 14 一样走正常收尾。
                msgRejected_.fetch_add(1, std::memory_order_relaxed);
                std::fprintf(stderr,
                    "[server:%s] biz pool rejected (shutting down), drop fd=%d\n",
                    name_.c_str(), conn->fd());
                conn->shutdown();
                return;
            }

            // ---- G5：每 256 条 Data 采样一次池队列水位（测量不进热路径）----
            if ((msgReceived_.load(std::memory_order_relaxed) & 0xFFu) == 0) {
                const std::size_t depth = bizPool_->pendingTasks();
                std::size_t prev = peakPending_.load(std::memory_order_relaxed);
                while (depth > prev &&
                       !peakPending_.compare_exchange_weak(
                           prev, depth, std::memory_order_relaxed)) {
                }
            }
        }
    }
}


// change  关闭
void TcpServer::stop(){
    if(!started_ || stopped_) return;

    // day16新增 打印心跳统计
        if (heartbeatTimeout_ > 0.0) {
        std::printf("[heartbeat] stats: timeout=%.2fs pings=%llu idleClosed=%llu\n",
                    heartbeatTimeout_,
                    static_cast<unsigned long long>(heartbeatPings()),
                    static_cast<unsigned long long>(heartbeatTimeouts()));
        // day17新增
        std::printf("[protocol] stats: frames=%llu errors=%llu\n",
                    static_cast<unsigned long long>(framesReceived()),
                    static_cast<unsigned long long>(protocolErrors()));

    }


    stopped_ = true;

    acceptor_.stop();

    if(bizPool_){
        bizPool_->stop();
        std::printf("[server:%s] biz stats: received=%llu sent=%llu rejected=%llu peakPending=%zu\n",
                    name_.c_str(),
                    static_cast<unsigned long long>(msgReceived()),
                    static_cast<unsigned long long>(msgSent()),
                    static_cast<unsigned long long>(msgRejected()),
                    peakPending());
    }

    for(auto& kv : connMaps_){
        EventLoop* io = kv.first;
        io->runInLoop(
            [this, io]{
                auto it = connMaps_.find(io);
                if(it != connMaps_.end()) it->second.clear();
            }
        );
    }

    pool_.stop();

    std::printf("[server:%s] conns peak=%d, stopped\n",
                name_.c_str(), peakConns_.load(std::memory_order_relaxed));
}

}// namespace reactor