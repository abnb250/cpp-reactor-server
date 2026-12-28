#pragma once

#include "net/Acceptor.h"
#include "net/EventLoopThreadPool.h"
#include "net/TcpConnection.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>

namespace reactor{

class EventLoop;
class ThreadPool;

class TcpServer{
public:
    using TcpConnectionPtr = TcpConnection::TcpConnectionPtr;
    using MessageCallback = TcpConnection::MessageCallback;

    // add
    using ComputeCallback = std::function<std::string(const std::string& )>;

    using ConnectionCallback = std::function<void(const TcpConnectionPtr& )>;
    using ConnectionMap = std::map<int, TcpConnectionPtr>;

    TcpServer(EventLoop* baseLoop, int port, std::size_t threadNum,
                std::string name = "server");
    ~TcpServer();

    TcpServer(const TcpServer& ) = delete;
    TcpServer& operator=(const TcpServer& ) = delete;

    // day16新增，心跳配置
    // timeoutSeconds <= 0：只回pong，不做空闲超时关闭
    // timeoutSeconds >  0：超过该秒数没有收到对端任何字节，就关闭连接
    void setHeartbeatTimeout(double timeoutSeconds);
    double heartbeatTimeout() const { return heartbeatTimeout_; }

    void start();
    void stop();

    void setMessageCallback(MessageCallback cb);
    void setConnectionCallback(ConnectionCallback cb);
    void setComputeCallback(ComputeCallback cb);  //

    void setBusinessThreadCount(std::size_t n);  //

    int listedfd() const {return acceptor_.listenfd(); }
    std::size_t threadNum() const {return pool_.threadCount(); }
    std::size_t businessThreadNum() const {return bizThreadNum_; } //
    const std::string& name() const  {return name_; }

    // day16 新增， 心跳观测，只读，不参与逻辑
    std::uint64_t heartbeatPings() const {
        return heartbeatPings_.load(std::memory_order_relaxed);
    }

    std::uint64_t heartbeatTimeouts() const {
        return heartbeatTimeouts_.load(std::memory_order_relaxed);
    }

    // add 只读计数
     std::uint64_t msgReceived() const { return msgReceived_.load(std::memory_order_relaxed); }
    std::uint64_t msgSent()     const { return msgSent_.load(std::memory_order_relaxed); }
    std::uint64_t msgRejected() const { return msgRejected_.load(std::memory_order_relaxed); }
    std::size_t   peakPending() const { return peakPending_.load(std::memory_order_relaxed); }
    int activeConnections() const { return activeConns_.load(std::memory_order_relaxed); }
    int peakConnections() const { return peakConns_.load(std::memory_order_relaxed); }

    // day17新增，新增两个只读观测计数
    // ---- 【P1-2】块 C5.6：帧层观测（只读，不参与逻辑）----
    // framesReceived：完整通过 decodeFrame 的帧数（含 Ping 控制帧、含未知 TLV 帧）
    // protocolErrors ：decodeFrame 返回 kProtocolError 的次数（每条坏连接只加一）
    // std::uint64_t framesReceived() const {
    //     return framesReceived_.load(std::memory_order_relaxed);
    // }
    // std::uint64_t protocolErrors() const {
    //     return protocolErrors_.load(std::memory_order_relaxed);
    // }
    std::uint64_t framesReceived() const{
        return framesReceived_.load(std::memory_order_relaxed);
    }
    std::uint64_t protocolErrors() const{
        return protocolErrors_.load(std::memory_order_relaxed);
    }


private:
    // day16 新增， 心跳动作
    void onHeartbeatTimer(EventLoop* ioloop);

    void onNewConnection(int connfd, const sockaddr_in& peer);
    void createConnectionInLoop(EventLoop* ioLoop, int connfd, const sockaddr_in& peer);
    // add
    void onMessage(EventLoop* ioLoop, const TcpConnectionPtr& conn, Buffer* buf);

    EventLoop* baseLoop_;

    const int port_;
    const std::string name_;
    std::size_t bizThreadNum_ = 0;        //

    Acceptor acceptor_;
    EventLoopThreadPool pool_;
    std::unique_ptr<ThreadPool> bizPool_; //
    std::map<EventLoop*, ConnectionMap> connMaps_;

    // day16 新增：心跳配置与计数：
    double heartbeatTimeout_ = 0.0;
    std::atomic<std::uint64_t> heartbeatPings_{0};     // 收到的 ping 数
    std::atomic<std::uint64_t> heartbeatTimeouts_{0};  // 因空闲被关闭的连接数

    MessageCallback messageCallback_;
    ConnectionCallback connectionCallback_;
    ComputeCallback computeCallback_;     //

    // add
    std::atomic<std::uint64_t> msgReceived_{0};
    std::atomic<std::uint64_t> msgSent_{0};
    std::atomic<std::uint64_t> msgRejected_{0};
    std::atomic<std::size_t>   peakPending_{0};
    std::atomic<int>           activeConns_{0};
    std::atomic<int>           peakConns_{0}; 

    // day17新增，计数
    // ---- 【P1-2】块 D6.2：帧层计数（io 线程 fetch_add，base 线程读数）----
    // std::atomic<std::uint64_t> framesReceived_{0};
    // std::atomic<std::uint64_t> protocolErrors_{0};
    std::atomic<std::uint64_t> framesReceived_{0};
    std::atomic<std::uint64_t> protocolErrors_{0};

    bool started_ = false;
    bool stopped_ = false;
};

}// namespace reactor