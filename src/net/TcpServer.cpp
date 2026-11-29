#include "net/TcpServer.h"

#include "net/EventLoop.h"

#include <arpa/inet.h>
#include <pthread.h>
#include <unistd.h>

#include <cstdio>
#include <utility>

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

void TcpServer::start(){
    if(started_) return;
    started_ = true;

    pool_.start(
        [this](EventLoop* io){
            printf("[io] ready epfd=%d, tid=%lu\n", io->epfd(), currentTid());
        }
    );

    for(EventLoop* io : pool_.loops()){
        connMaps_.emplace(io, ConnectionMap());
    }

    if(connMaps_.empty()){
        connMaps_.emplace(baseLoop_, ConnectionMap());
    }

    acceptor_.listen();

    std::printf("[server:%s] listening on %d, io threads=%zu, listenfd=%d\n",
                name_.c_str(), port_, pool_.threadCount(), acceptor_.listenfd());
}

void TcpServer::onNewConnection(int connfd, const sockaddr_in& peer){
    EventLoop* ioLoop = pool_.getNextLoop();

    std::printf("[accept] fd=%d, peer=%s -> epfd=%d tid=%lu\n",
                connfd, peerToString(peer).c_str(), ioLoop->epfd(), currentTid());

    if(ioLoop->isInLoopThread()){
        createConnectionInLoop(ioLoop, connfd, peer);
        return;
    }

    ioLoop->queueInLoop(
        [this, ioLoop, connfd, peer](){
            createConnectionInLoop(ioLoop, connfd, peer);
        }
    );
    // createConnectionInLoop(ioLoop, connfd, peer);
    // return;

}

void TcpServer::createConnectionInLoop(EventLoop* ioLoop, int connfd, const sockaddr_in& peer){
    ioLoop->assertInLoopThread();

    auto tableIt = connMaps_.find(ioLoop);
    if(tableIt == connMaps_.end()){
        std::fprintf(stderr, "[server:%s] no conn table for epfd=%d, drop fd=%d\n",
                     name_.c_str(), ioLoop->epfd(), connfd);
        ::close(connfd);
        return;
    }

    ConnectionMap& conns = tableIt->second;
    TcpConnectionPtr conn = TcpConnection::create(ioLoop, connfd, peer);
    conns[connfd] = conn;

    conn->setMessageCallback(messageCallback_);
    conn->setCloseCallback(
        [this, ioLoop](const TcpConnectionPtr& c){
            auto it = connMaps_.find(ioLoop);
            if(it != connMaps_.end()){
                it->second.erase(c->fd());
            }
            std::printf("[conn] closed fd=%d epfd=%d tid=%lu\n",
                    c->fd(), ioLoop->epfd(), currentTid());
            if(connectionCallback_) connectionCallback_(c);
        }
    );

    conn->connectEstablished();
    std::printf("[conn] created fd=%d epfd=%d tid=%lu peer=%s\n",
                connfd, ioLoop->epfd(), currentTid(), conn->peerAddrString().c_str());
    if(connectionCallback_) connectionCallback_(conn);
}

void TcpServer::stop(){
    if(!started_ || stopped_) return;
    stopped_ = true;

    acceptor_.stop();

    for(auto& kv : connMaps_){
        EventLoop* io = kv.first;
        if(io->isInLoopThread()){
            kv.second.clear();
        }
        else{
            io->queueInLoop(
                [this, io](){
                    auto it = connMaps_.find(io);
                    if(it != connMaps_.end()) it->second.clear();
                }
            );
        }
    }

    pool_.stop();

    std::printf("[server:%s] stopped\n", name_.c_str());
}

}// namespace reactor