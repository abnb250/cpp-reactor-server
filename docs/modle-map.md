# moudle-map

> 更新时间：Day 9（单线程 Reactor 验收）
> 当前模型：**单线程 Reactor**。Day 10 起演进为「主从 Reactor + 线程池」，本文档随之更新。

<br>

## EventLoop
***
**输入：**  
EpollPoller 的活跃事件列表；  
别人调 loop() / updateChannel() / removeChannel()

**输出：**  
调 channel->handleEvent(revents)；  
把 Channel 转交给 EpollPoller 做 epoll_ctl

**做什么：**  
服务器的死循环；  
同时调度Channel和EpollPoller；  
获取EpollPoller给的活跃事件列表，列表每个Channel回调已发生事件；  
获取Channel给的要添加/删除的channel，驱使Epollpoller负责添加/删除

**不做什么：**  
不读数据、不认业务、不 close fd、不持有 Channel

**设计细节：**
unique_ptr指向EpollPoller


<br>

## EpollPoller
***
**输入：**  
EventLoop给的要添加/删除的channel；  
EventLoop给的超时时间；  
epoll_wati给的就绪事件fd和事件类型；

**输出：**  
给EventLoop的活跃事件列表；

**做什么：**  
封装epoll，管理epfd，维护fd查channel表；  
获取EventLoop给的channel，使用epoll_ctl()添加到/删除自 epoll；  
获取EventLoop给的超时时间，使用epoll_wati()等待就绪事件，  
    将就绪fd和事件类型添加到就绪时间列表。


**不做什么：**  
不持有channel、不调业务回调、不读数据、不决定关心哪些事件

**设计细节：**
使用哈希表存fd查channel的表；  
将channel同步到epoll，自动判断ADD还是MOD；  
channel先从epfd摘掉，再从哈希表erase

<br>

## Channel
***
**输入：**  
服务器的loop，对应的fd；  
回调的function；  
已发生的事件

**输出：**  
关心的事件类型；  
对应的fd；

**做什么：**  
设置回调时回调什么function；  
设置关心的事件类型；  
回调已发生事件；  
驱使EventLoop安排epoll_ctl

**不做什么：**  
不持有fd，不读数据，不碰epoll_ctl，不close fd

**设计细节：**
handleEvent()，回调先拷贝再分发，防止回调过程中自行析构；  
handleEvent(), 先读后写，可能改变状态（读出错 → 关闭）。

<br>

## Acceptor
***
**输入：**  
所属loop，要监听的端口port；  
socket()返回的监听fd；
新连接回调
accept4()返回的connfd


**输出：**  
监听fd、监听状态；  
把accept4()得到的connfd和对端地址peerAddr交给回调

**做什么：**  
使用socket()请内核创建一个套接字，并返回监听fd；  
对监听fd进行bind、listen、set_nonblocking；  
设置新连接回调
让监听fd关心可读事件，由Channel安排同步到epfd；  
accept4()，并回调新连接回调


**不做什么：**  
不读写、不注册connfd，不创建TcpConnection

**设计细节：**
使用unique_ptr指向acceptChannel；
先reset acceptChannel，再close监听fd；

<br>

## Buffer
***
**输入：**  
可读区要消费的字节长度；  
要写入可读区的内容起点位置和字节长度；  
要读入数据的fd；

**输出：**  
前置区大小、可读区大小、可写区大小；
可读区开头位置指针、指向'\n'的指针；  
读fd的可用数据实际读到的字节数；  
读fd的可用数据时的errno(上一次系统调用失败的原因编号)。

**做什么：**  
维护一个char类型的vector作为输入输出缓存；  
使用两个下标维护缓存的前置区、可读区、可写区；  
告诉外界前置区、可读区、可写区的相关信息(大小、位置);  
消费可读区中字节长度为len的内容；  
向可写区写入从data位置长度len字节的内容(必要扩容)；
从指定fd读入可用数据，可读字节数和errno传给上级。

**不做什么：**  
不知道 fd 是什么语义、不决定消息边界、不 close 任何东西

**设计细节：**
确认要不要扩容时，能够通过移动来促使放入成功，就不扩容；  
内部区域移动/写入可写区 使用copy。

<br>

## TcpConnection
***
**输入：**  
所属的循环loop、已建立连接的已连接套接字fd、客户端地址；  
连接可读时的回调、连接关闭时的回调；  
要发送给内核缓冲区的字符串data；  

**输出：**  


**做什么：**  


**不做什么：**  


**设计细节：**


<br>
