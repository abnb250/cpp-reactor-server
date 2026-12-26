#include "net/TcpServer.h"

#include "net/EventLoop.h"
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

//  add  io线程  搬与算的分界线
void TcpServer::onMessage(EventLoop* ioLoop, const TcpConnectionPtr& conn, Buffer* buf){
    // day16 新增： 心跳控制帧
    // 必须在computeCallback/业务池分支之前
    // 空指针不进池，不被慢业务排队，也不算业务消息
    // 【day17预留】这里现在只认，一次recv恰好拿到完整的“ping\n”
    // 半包/粘包/多包 由明天的长度前缀帧层处理
    if(buf->readableBytes() == 5 && std::memcmp(buf->peek(), "ping\n", 5) == 0){
        buf->retrieve(5);
        heartbeatPings_.fetch_add(1, std::memory_order_relaxed);  // 【P1-2】只加计数
        if(conn->connected()){
            conn->send("pong\n");
        }
        return;
    }


    // 没配业务计算
    if(!computeCallback_){
        if(messageCallback_) messageCallback_(conn, buf);
        return;
    }

    // 搬 —— 把字节从buffer里面搬出来
    // 不能把buf或buf->peak()传给池，inputbuffer_是连接的成员，下一轮handleRead会覆盖它
    // 池线程去读它 = 读一个正在被io线程改的内存 = 数据错乱/ASan UAF
    // 代价是用一次拷贝，换取池里不知道buffer存在
    std::string req = buf->retrieveAllAsString();
    if(req.empty()) return;

    msgReceived_.fetch_add(1, std::memory_order_relaxed);

    // 对照组，没开池，就地算
    if(!bizPool_){
        std::string resp = computeCallback_(req);
        if(conn->connected()) conn->send(resp);
        msgSent_.fetch_add(1, std::memory_order_relaxed);
        return;
    }

    // 算 —— 打包成池任务（捕获三样，回投runInLoop
    // 捕获三样东西，一个都不许多：
    // req —— 值拷贝，输入。
    // conn —— shared_ptr 值拷贝：保证任务执行期间连接对象还活着，且能判connected（）
    // ioLoop —— 裸指针，回投用。EventLoopThreadPool 保证stop（）前都活着

    // 池任务里不持有强引用，只留一个观察者
    std::weak_ptr<TcpConnection> weakConn = conn;

    const bool accept = bizPool_->enqueue(
        [this, weakConn, ioLoop, req = std::move(req)]() mutable{
            std::string resp = computeCallback_(req);

            ioLoop->runInLoop(
                [this, weakConn, resp = std::move(resp)](){
                    if(auto c = weakConn.lock()){      // 连接还活着才发
                        if(c->connected()) c->send(resp);
                        msgSent_.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            );
        }
    );

    if(!accept){
        msgRejected_.fetch_add(1, std::memory_order_relaxed);
        std::fprintf(stderr,"[server:%s] biz pool rejeceted (shutting down), drop fd=%d\n",
                    name_.c_str(), conn->fd());
        conn->shutdown();
        return;
    }

    // 采样队列水位
    if((msgReceived_.load(std::memory_order_relaxed) & 0xFFu) == 0){
        const std::size_t depth = bizPool_->pendingTasks();
        std::size_t prev = peakPending_.load(std::memory_order_relaxed);
        while(depth > prev &&
            !peakPending_.compare_exchange_weak(prev, depth, std::memory_order_relaxed)){}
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