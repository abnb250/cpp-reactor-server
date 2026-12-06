#pragma once

#include "net/Acceptor.h"
#include "net/EventLoopThreadPool.h"
#include "net/TcpConnection.h"

#include <atomic>
#include <cstddef>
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

    void start();
    void stop();

    void setMessageCallback(MessageCallback cb);
    void setConnectionCallback(ConnectionCallback cb);

    int listedfd() const {return acceptor_.listenfd(); }
    std::size_t threadNum() const {return pool_.threadCount(); }
    const std::string& name() const  {return name_; }

private:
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

    MessageCallback messageCallback_;
    ConnectionCallback connectionCallback_;
    ComputeCallback computeCallback_;     //

    // add
    std::atomic<std::uint64_t> msgReceived_{0};
    std::atomic<std::uint64_t> msgSent_{0};
    std::atomic<std::uint64_t> msgRejected_{0};
    std::atomic<std::size_t>   peakPending_{0};
    std::atomic<int>           activeConns_{0};
    std::atomic<int>           peakConns_P{0}; 

    bool started_ = false;
    bool stopped_ = false;
};

}// namespace reactor