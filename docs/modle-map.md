# moudle-map

> 更新时间：Day 9（单线程 Reactor 验收）
> 当前模型：**单线程 Reactor**。Day 10 起演进为「主从 Reactor + 线程池」，本文档随之更新。

<br>

## 术语卡
***
词|定义
|---|---|
拥有（own）	|决定它何时析构，持 shared_ptr/unique_ptr
持有/借用（store/borrow）	|只存指针或 fd 数字，不负责释放
输入	|别人给它的（注入的依赖、外部方法调用、数据字节）
中间产物	|它自己系统调用拿到的（accept4 的 connfd、epoll_wait 的结果），归“做什么”
EPOLLIN / 可读	|有数据可读（或对端关闭）
EPOLLOUT / 可写	|发送缓冲区有空位，可以继续发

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
服务器的死循环，驱动 poller_->poll(-1, activeChannels)，  
    每轮清空活跃列表；  
同时调度Channel和EpollPoller；  
获取EpollPoller给的活跃事件列表，  
    遍历列表，对每个Channel调handleEvent(revents)；  
获取Channel给的要添加/删除的channel，驱使Epollpoller负责添加/删除  

**不做什么：**  
不读数据、不认业务、不 close fd、不持有 Channel  

**设计细节：**
unique_ptr指向EpollPoller；  
poll 返回 EINTR 时不退出、直接重试。  


<br>

## EpollPoller
***
**输入：**  
EventLoop给的要添加/删除的channel；  
EventLoop给的超时时间；  
内核(epoll_wati)给的就绪事件fd和事件类型；  

**输出：**  
给EventLoop的活跃事件列表；  

**做什么：**  
封装epoll，管理epfd，维护fd查channel表；  
获取EventLoop给的channel，使用epoll_ctl()添加到/删除自 epoll；  
获取EventLoop给的超时时间，使用epoll_wait()等待就绪事件，  
    将就绪fd和事件类型添加到就绪事件列表。  


**不做什么：**  
不持有channel、不调业务回调、不读数据、不决定关心哪些事件  

**设计细节：**
使用有序红黑树(map)存fd查channel的表；  
将channel同步到epoll，自动判断ADD还是MOD；  
channel先从epfd摘掉，再从有序红黑树(map) erase  

<br>

## Channel
***
**输入：**  
服务器的loop，对应的fd；  
回调的function；  
已发生的事件  

**输出：**  
访问器，关心的事件类型；  
访问器，对应的fd；  

**做什么：**  
保存三个回调（read/write/close）；  
设置关心的事件类型；  
对已发生事件按revents 位分派到对应回调；  
驱使EventLoop安排epoll_ctl  

**不做什么：**   
不用有fd，不读数据，不碰epoll_ctl，不close fd  

**设计细节：**  
handleEvent()，回调先拷贝再分发，防止回调过程中自行析构；  
handleEvent(), 先读后写：读可能触发关闭，  
    写之前状态已变，所以必须分开判断”。  

<br>

## Acceptor
***
**输入：**  
所属loop，要监听的端口port；  
新连接回调；  
自己创建的socket()返回的监听fd；  
自己调用accept4()返回的connfd   


**输出：**  
监听fd、监听状态；  
把accept4()得到的connfd和对端地址peerAddr交给回调  

**做什么：**  
使用socket()请内核创建一个套接字，并返回监听fd；  
对监听fd进行bind、listen、set_nonblocking；  
设置新连接回调；  
让监听fd关心可读事件，由Channel安排同步到epfd；  
accept4()，并回调新连接回调，循环到EAGAIN  


**不做什么：**  
不读写、不注册connfd，不创建TcpConnection  

**设计细节：**  
监听fd有对应channel；  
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
把前 len 字节标记为已消费（只挪读下标，不搬内存）；  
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
所属的循环loop、已建立连接的已连接套接字fd、对端地址；  
收到消息时的回调、连接关闭时的回调；  
要发送给内核缓冲区的字符串data；  

**输出：**  
连接fd、连接状态、客户端地址(字符串)；  
传给业务端(messageCalback)的对自己临时强引用和buffer指针；  
向内核缓冲区发送得到的字符串data；  


**做什么：**  
设置收到消息的回调、连接关闭时的回调；  
设置连接fd对应channel的三个回调并设置channel关心可读；  
向内核发送字符串data；  
关闭连接，移除channel，close fd，调用关闭回调；  
    remove() → close(fd) → closeCallback() 顺序不可换；  
有错误时调用handleError，从socket取出内核记录的异步错误码再关闭  

**不做什么：**  
不认识 echo/登录等任何业务；不知道 listenfd 存在  

**设计细节：**
连接fd有对应channel；  
inputBuffer管理从内核读到的内容，ouputBuffer管理要给内核的内容；  
要send时，先判断buffer可读区，为空直接发给内核，  
    非空，追加到buffer，设置关心可写；  
使用弱指针的lock()来确定连接对象是否还活着；  
handleRead/handleWrite 开头  
    TcpConnectionPtr guard = shared_from_this()，  
    把对象钉到函数返回”；  
所有回调必须捕获 weak_ptr（shared_ptr 会循环引用，this 会 UAF）；  
sendInLoop 里 EAGAIN 不是错误，只有非 EAGAIN/EINTR 才 handleError；  
析构时先reset channel，再close 连接fd；  
close做成幂等的；  

<br>
