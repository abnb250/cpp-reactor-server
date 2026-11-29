#pragma once

#include "net/Acceptor.h"
#include "net/EventLoopThreadPool.h"
#include "net/TcpConnection.h"

#include <cstddef>
#include <functional>
#include <map>
#include <string>

namespace reactor{

class EventLoop;

class TcpServer{
public:
    using TcpConnectionPtr = TcpConnection::TcpConnectionPtr;
    using MessageCallback = TcpConnection::MessageCallback;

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

    EventLoop* baseLoop_;

    const int port_;
    const std::string name_;

    Acceptor acceptor_;
    EventLoopThreadPool pool_;
    std::map<EventLoop*, ConnectionMap> connMaps_;

    MessageCallback messageCallback_;
    ConnectionCallback connectionCallback_;

    bool started_ = false;
    bool stopped_ = false;
};

}// namespace reactor