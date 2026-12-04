# Debug Log

## Day 1：阻塞 echo server 第二个客户端无回显

- 现象：第一个 nc 连接后收发正常；第二个 nc 能连上，但发数据没有回显。
- 原因：服务端 accept 后进入内层 recv 循环，阻塞处理第一个连接，没有回到 accept。
- 结论：阻塞 IO + 单线程只能串行服务一个连接。
- 下一步：改成非阻塞 + epoll LT，单线程同时处理多个客户端。

## Day1 nc 命令把 IP 和端口写成点号导致“连不上”
- 现象：`nc 127.0.0.1.8888` 报 `missing port number`，误以为服务端 accept 有问题。
- 原因：IP 和端口之间必须用空格或冒号，点号会被当成主机名。
- 修复：`nc 127.0.0.1 8888`，accept/recv/send 全部正常。
- 教训：客户端连不上，先看客户端命令，再看服务端。

---

## Day2 epoll_create1(0) 写成 epoll_create(0)
- 现象：程序启动即打印 `epoll_create: Invalid argument` 并退出
- 定位：strace 确认调的是 epoll_create(0)，返回 -1 EINVAL
- 原因：epoll_create 的 size 参数是历史遗留，但内核要求必须 > 0；
        传 0 非法。epoll_create1 的参数是 flags，才可以传 0
- 修复：改用 `epoll_create1(0)`
- 教训：epoll_create 和 epoll_create1 名字像、参数语义完全不同；
        perror 前缀要和实际调用一致，否则日志会误导排查方向

---

## day3 重启服务器报 Address already in use
### 现象
第一次 ./build/echo_epoll_lt 正常；Ctrl+C 后立刻再跑，
bind 失败：`bind: Address already in use`，进程退出。
等约 60 秒后再跑又正常。

### 排查过程
1. 查端口占用：`ss -tanp | grep 8888`  
   输出显示一条 TIME_WAIT 状态的连接，本地端口 8888  
   TIME-WAIT 0      0           127.0.0.1:8888     127.0.0.1:51928   
2. 查 TIME_WAIT 来源：上一个服务器进程主动 close 连接后，
   内核保留该四元组 2×MSL（Linux 约 60 秒），防止旧包干扰新连接
3. 对照 man 7 socket：SO_REUSEADDR 允许 bind 忽略
   TIME_WAIT 占用，但必须在 bind 之前设置

### 根因
监听 socket 未设 SO_REUSEADDR。TIME_WAIT 期间
(ip, port) 仍被内核占用，bind 返回 EADDRINUSE。

### 修复
在 bind 之前：
    int opt = 1;
    setsockopt(listenfd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

### 验证
恢复 setsockopt 后，连续「启动→Ctrl+C→启动」10 次，
均正常 bind，无 EADDRINUSE。ss 仍能看到 TIME_WAIT，
但 bind 不再受阻。

---

cat >> docs/debug-log.md <<'EOF'
## Day 6: Channel 析构未 remove 导致 epoll 残留

### 现象
连接关闭后 close(fd)，但没从 epoll 摘除。客户端反复连接/断开 100 次后，
偶发段错误，GDB backtrace 指向 Channel::handleEvent，但该 Channel 已析构。

### 定位
strace -e epoll_ctl 观察，close(fd) 之后没有 EPOLL_CTL_DEL。
fd 被内核复用给新连接后，epoll_wait 把事件投给旧 Channel 的 data.fd，
EpollPoller 查 channels_ 拿到悬空指针 → UAF。

### 修复
~Channel() 调用 remove()；EpollPoller::removeChannel 加“未注册直接返回”判断。

### 验证
strace 确认 EPOLL_CTL_DEL 出现在 close 之前；反复连接 100 次 ASan 无报错。
EOF

---

## Day 8：客户端断开时服务端 heap-use-after-free（Channel 已被回调析构）

### 现象

单客户端 echo 正常。客户端 Ctrl+C 断开后，服务端必现崩溃，ASan 报：

```text
ERROR: AddressSanitizer: heap-use-after-free
READ of size 4 at 0x... thread T0
    #0 reactor::Channel::handleEvent(unsigned int)  Channel.cpp:52
    #1 reactor::EventLoop::loop()                  EventLoop.cpp:17
freed by thread T0 here:
    #4 reactor::TcpConnection::~TcpConnection()    TcpConnection.cpp:33
    #13 operator()                                 TcpConnection.cpp:46
```

`0x...` 位于一个 120 字节的 Channel 对象内部偏移 16 处。

### 复现

```bash
./build/bin/day8_echo_reactor
# 另开终端
nc 127.0.0.1 8888
hello        # 有回显
# Ctrl+C 断开客户端 → 服务端 ASan 报错并 abort
```

### 定位过程

1. `strace` 抓关闭路径，顺序正常：

   ```text
   readv(5, [...], 2) = 0          ← 对端 FIN
   epoll_ctl(3, EPOLL_CTL_DEL, 5, NULL) = 0
   close(5) = 0
   ```

   说明 `handleClose` 的“DEL → close → 通知上层”没写反。

2. 看 ASan 的两段栈：

   - **释放点**：`TcpConnection.cpp:46` 的读回调 lambda 结束 → 局部 `conn`（shared_ptr）析构 → 引用计数归零 → `~TcpConnection` → `channel_.reset()` → `~Channel`；
   - **访问点**：`Channel::handleEvent` 第 52 行，在 `readCb()` 返回之后。

   即：**Channel 在它自己的 handleEvent 还没返回时就被析构了。**

3. 对照 `Channel.cpp`：

   ```cpp
   void Channel::handleEvent(uint32_t revents) {
       revents_ = revents;
       EventCallback readCb = readCallback_;
       // ...
       if (revents_ & (EPOLLHUP | EPOLLERR)) { if (closeCb) closeCb(); }
       if (revents_ & (EPOLLIN | ...)) { if (readCb) readCb(); }
       if (revents_ & EPOLLOUT) { if (writeCb) writeCb(); }   // ← 第 52 行
   }
   ```

   回调虽然已经拷贝到局部，但**条件判断用的还是成员 `revents_`**。读 `revents_` 就等于访问 `this`，而 `this` 已经没了。

4. 另一个问题：`EPOLLHUP | EPOLLERR` 分支处理完没有 `return`，同轮如果还带 `EPOLLIN`，会在已关闭的连接上继续派发。

### 根因

完整调用链：

```text
Channel::handleEvent
  └─ readCallback_()
       └─ lambda: auto conn = weak.lock(); conn->handleRead();
            recv 返回 0
            → handleClose()
                 → channel_->remove()          // EPOLL_CTL_DEL
                 → close(fd)
                 → closeCallback_(shared_from_this())
                      → EchoServer: connections_.erase(fd)   // 丢掉 map 里的强引用
            ← handleRead 返回
       ← lambda 返回，局部 conn 析构，引用计数归零
            → ~TcpConnection → channel_.reset() → ~Channel
  ← 回到 handleEvent，继续读 revents_ → heap-use-after-free
```

`weak_ptr` 只保证“**调用前**连接对象还活着”，它管不了“**回调返回后** Channel 自己还活着”。拷贝回调解决了“回调对象还在不在”，但没解决“`this` 还在不在”。

### 修复

`Channel::handleEvent` 分发期间不碰任何成员：

```cpp
void Channel::handleEvent(uint32_t revents) {
    revents_ = revents;              // 只在最前面写一次

    EventCallback readCb  = readCallback_;
    EventCallback writeCb = writeCallback_;
    EventCallback closeCb = closeCallback_;

    if (revents & (EPOLLHUP | EPOLLERR)) {
        if (closeCb) closeCb();
        return;                      // 错误/挂断处理完立即返回
    }
    if (revents & (EPOLLIN | EPOLLPRI | EPOLLRDHUP)) {
        if (readCb) readCb();
    }
    if (revents & EPOLLOUT) {
        if (writeCb) writeCb();
    }
}
```

两个要点：

1. **条件一律用参数 `revents`**，它在线程栈上，对象析构也不受影响；
2. `closeCb` 之后 `return`，避免在已关闭连接上继续派发。

`TcpConnection` 侧保持原设计：

- 三个回调捕获 `weak_ptr`，`lock()` 判活；
- 关闭顺序 `remove() → close(fd) → closeCallback_(erase)`；
- `closed_` 防重复关闭，`fdClosed_` 防重复 close。

### 验证

```bash
# 1. 单连接 100 次连断，ASan 无报错
for i in {1..100}; do (sleep 0.1) | timeout 1 nc 127.0.0.1 8888 & done
wait

# 2. DEL 在 close 之前，且单次连接只 close 一次
strace -f -e trace=epoll_ctl,close -o /tmp/day8.strace ./build/bin/day8_echo_reactor
grep -c 'close(5)' /tmp/day8.strace      # 期望 1

# 3. fd 不泄漏
PID=$(pgrep -f 'build/bin/day8_echo_reactor' | head -n1)
ls /proc/$PID/fd | wc -l                 # 压测前后一致
```

### 复盘（面试可以这么讲）

“我在 Day 8 遇到过一个 UAF：客户端断开时，读回调里 `handleClose` 通知上层 `erase`，连接引用计数归零，`~TcpConnection` 把成员 `Channel` 也析构了；但此刻 `Channel::handleEvent` 还在栈上，回调返回后它继续读成员 `revents_`，访问的就是已释放内存。修复是让 `handleEvent` 先把三个回调拷到局部、条件只用参数 `revents`、错误分支直接 `return`，保证分发期间不碰 `this`。这件事让我分清了两层生命周期：`weak_ptr` 保证的是连接对象在回调执行期间活着，而分发函数自己的 `this` 是否有效，必须由分发逻辑自己保证。”

### 排查中踩的两个坑

1. **`printf` 不带 `\n`**：stdout 行缓冲，日志一直留在缓冲区里，看起来像“服务端没收到数据”，其实是没刷新。定位阶段一度误判成读事件没触发。
2. **改完源码没重编**：ASan 报告里的 BuildId 和上一次完全一样，说明跑的仍是旧二进制。以后看 BuildId 或 `ls -l build/bin/...` 的时间戳，确认新程序真的生效。

---

## day9: sizeof 用在指针或容器上永远是“类型大小”，不是“数据长度”
现象：客户端只发出每条消息的前 32 字节，服务端回显无 '\n'，readLine 永远等不到整行。
定位：sendAll(fd, line.data(), sizeof(line)) —— sizeof(std::string) == 32。
修复：改为 line.size()。
教训：sizeof 只对裸数组/内置类型等于长度；对指针是 8，对容器是对象大小。

---

## Day 9: 一次可读被当成一条消息，一条命令被处理两遍

### 现象
压测客户端 ok/mismatch 全绿，看不出问题。但在 MessageCallback 里加一行探针
打印 readableBytes() 后发现：一条 1411 字节的消息被内核拆成 8 + 1403 两次可读事件，
MessageCallback 被调用两次，服务端也回发了两次。
把业务从"整块回显"改成"按 '\n' 切行"之后，第一次那 8 字节里没有 '\n'，
这条消息直接卡住不回声，客户端超时，压测才暴露出 failed。

### 定位
`MessageCallback` 里直接 `peek()` + `retrieveAll()` 并回发，隐含假设"一次可读 == 一条消息"。
Day 8 的 echo 在字节层面是透明的（8 + 1403 拼起来仍然正确），所以这个假设一直被掩盖；
一旦业务需要"按消息处理"（心跳、长度协议、登录请求），半包就会被当成一条独立命令。

### 修复
1. Buffer 增加 findEOL()，业务循环"切出一整行才处理"；
2. 切不出 '\n' 就 break，剩余字节留在 inputBuffer_ 等下一次可读事件；
3. 连接表 erase 前用 it->second == conn 做身份校验，防止 fd 复用删错连接；
4. handleRead/handleWrite 加 shared_from_this() guard，防止回调中途析构后继续访问成员。

### 验证
splitMs=20 的半包压测 20 条全 ok；服务端 lines 计数 = 消息条数（不是事件次数）；
strace 确认 EPOLL_CTL_DEL 在 close 之前且 close 只出现一次；40 个短连接后 fd 数回落。

---

## Day 10: 任务抛异常导致整个服务器进程 abort

### 现象
线程池测试里提交一个 throw std::runtime_error 的任务，
进程直接输出 "terminate called after throwing an instance of 'std::runtime_error'"
并 Aborted (core dumped)，后续任务一条都没执行，客户端全部断线。

### 定位
workerLoop 里直接调用 task()，异常穿过线程函数。
C++ 标准规定异常逃出线程入口会调用 std::terminate，
所以这不是"单个任务失败"，而是"整个进程被干掉"。
另外排查时还发现两个连带问题：
1) stop() 若先 clear 队列再 join，已受理的任务会丢；
2) 若在持锁状态下 join，worker 拿不到锁看停止位，进程死锁。

### 修复
1) workerLoop 内用 try/catch(const std::exception&) + catch(...) 兜住所有异常；
2) stop() 改为"排空"语义：置位后 notify_all，worker 直到队列空才退出；
3) 置位在锁内，notify/join 在锁外；任务体在锁外执行，支持任务内再提交；
4) enqueue 返回 bool，停止后明确拒收，不静默吞任务。

### 验证
10 万任务计数精确 100000；停止后 enqueue 返回 false；
抛异常后下一条任务照跑；任务内再提交不死锁；TSan 无 data race。
EOF

---

## Day 11: EventLoop 在主线程构造、在子线程运行，第一行就 abort

### 现象
按直觉写了 EventLoop loop; std::thread t([&]{ loop.loop(); });
线程一启动就打印
[FATAL] EventLoop(epfd=4) used from wrong thread
并 Aborted (core dumped)。
把 assertInLoopThread() 临时注释掉之后程序"能跑"，但几秒后随机崩溃，
栈顶在 EpollPoller::poll 的 channels_.find。

### 定位
EventLoop 的 threadId_ 在构造函数里写下，等于"谁构造它"。
在主线程构造、子线程运行，isInLoopThread() 恒为 false。
注释掉断言后，两件事同时发生：
1) 主线程拿着 loop_ 指针去 updateChannel（Day 12 的分发逻辑会这么做）；
2) 子线程在 channels_ 里 find。
unordered_map 被两根线程同时读写，插入触发 rehash 时读到半截指针，随机崩溃。

### 修复
1) EventLoopThread::threadFunc 里在**子线程栈上**构造 EventLoop，主线程只拿指针；
2) startLoop 用 mutex + condition_variable 等"loop_ 已发布"再返回，杜绝 main 拿到空/半初始化指针；
3) assertInLoopThread 保留在 loop() 第一行与 update/removeChannel 入口，作为长期契约；
4) 退出用 quit() 置原子标志 + poll 超时 1000ms，join 在置位之后，绝不 pthread_cancel。

### 验证
day11_loopthread_test 中 [sub] tid 与 [main] tid 不同、isInLoopThread=1；
--wrong-thread 模式稳定 abort 且打印两个线程 id；
strace 显示 clone3 与 epoll_create1 在同一线程；
stopLoop 约 1000ms 返回，进程 exit=0。
EOF

---

cat >> docs/debug-log.md <<'EOF'
## Day 11: 关停池子时程序卡了 3 秒——串行 stop 的代价

### 现象
3 个 sub loop 的池子，Ctrl+C 之后进程要 3 秒才退干净；压测脚本里表现为
"改完配置重启要等好几秒"，N 越大越明显。

### 定位
EventLoopThreadPool::stop() 最初写成：
for (auto& t : threads_) t->stopLoop();   // quit + join 一次做完
每个 stopLoop 都要等自己那个 loop 从 epoll_wait 超时返回，
而 epoll_wait 超时是 1000ms，于是总时间 = N × 1s。

### 修复
拆成两遍：
1) for (auto& t : threads_) t->quit();   // 同时按下所有停止键
2) for (auto& t : threads_) t->join();   // 再统一等待
实测 N=3 从 ~3000ms 降到 ~1000ms。

### 验证
day11_sub_loops_test 3 输出 [life] stop() of 3 loops took ~1000ms；
time 总耗时 ~2.4s（含 1.2s 观察窗口）；TSan 无 data race。
后续：Day 13 加 eventfd 唤醒后，quit 不再需要等超时，这笔延迟会彻底消失。
EOF

---

cat >> docs/debug-log.md <<'EOF'
## Day 12: 主线程构造 TcpConnection，connectEstablished 第一行就 abort

### 现象
把 Day 8 的 EchoServer 接进 Day 11 的池子，在 Acceptor 回调里直接
TcpConnection::create(ioLoop, connfd, peer) + connectEstablished()，
进程立刻打印
[FATAL] EventLoop(epfd=5) used from wrong thread
        current : <main tid>
        owner   : <sub tid>
并 Aborted (core dumped)，exit=134。
临时注释掉 assertInLoopThread 之后"能跑"，但几个连接之后开始随机段错误，
栈顶在 EpollPoller::poll 的 channels_.find。

### 定位
TcpConnection 的 Channel 绑定的是目标 sub loop，而 enableReading() 会走
Channel::update → EventLoop::updateChannel → EpollPoller::updateChannel，
最终改的是 sub loop 的 channels_（std::unordered_map）。
在主线程调用它，等于让两根线程同时读写同一张表；
更隐蔽的是 epoll_ctl ADD 完成后，sub 线程可能立刻收到 EPOLLIN，
而此时 messageCallback 还没注入完。

### 修复
1) 每个 EventLoop 增加 pendingFunctors_ + pendingMutex_，提供 queueInLoop()；
2) loop() 每轮 poll + 分发之后调 doPendingFunctors()，把队列 swap 出来在锁外执行；
3) Acceptor 回调里只做三件事：accept 到 fd、getNextLoop() 选 loop、queueInLoop 投递
   "建连接"这个动作；所有 Channel 注册都在目标 loop 线程里完成；
4) loop() 退出前再 drain 一次，保证 stop() 投递的"清空连接表"任务不会丢。

### 验证
day12_queue_test 3：任务 tid 与对应 loop 的 tid 相同、三个 epfd 互异、
maxLatency≈1000ms（无 eventfd 唤醒）、exit=0；
--direct 模式稳定 abort 且打印 current / owner 两个线程 id。
EOF

---

cat >> docs/debug-log.md <<'EOF'
## Day 12: 关停时进程 abort，栈顶在 ~Channel → removeChannel

### 现象
多线程 echo 跑几分钟后 Ctrl+C / 或让 base loop 主动 quit，进程在退出最后一步打印
[FATAL] EventLoop(epfd=5) used from wrong thread
然后 Aborted (core dumped)。Ctrl+C 强制杀进程时反而看不到（来不及析构）。

### 定位
TcpServer 的 connMaps_ 是成员，析构发生在 main 线程。如果连接没在
它所属的 sub loop 里被清掉，最后一个 shared_ptr 就会在 main 线程释放，
~TcpConnection → channel_.reset() → ~Channel → loop_->removeChannel()
→ assertInLoopThread → abort。
两种写法都会走到这里：
  ① 直接在 stop() 里 connMaps_.clear()（在主线程清表）；
  ② 清表任务投递晚于 quit，loop 已经退出，任务永远不执行。

### 修复
固定为三段：
1) acceptor_.stop()      停接入（base 线程）
2) 给每条 io loop 投递“清空自己的连接表”     ← 必须早于 quit
3) pool_.stop()          先全 quit 再全 join
并在 EventLoop::loop() 的 while 之后补一次 doPendingFunctors()，
保证“退出前一定把队列清干净”。不变式：投递早于 quit + 退出前 drain
   ⇒ 每个清表任务必在 owner 线程退出前执行。

### 验证
恢复正确顺序后，连接建立/关闭日志的 epfd 与 tid 完全一致；
退出时无 FATAL，exit=0。把第 2 步改成在主线程 connMaps_.clear()，
可稳定复现上面的 abort。
EOF

cat >> docs/debug-log.md <<'EOF'
## Day 12: 新连接要等 1 秒才被回显

### 现象
nc 连上 8888 立刻发数据，服务端要 ~1 秒后才回显。
strace -f -tt 显示 accept4 与目标 loop 的 EPOLL_CTL_ADD 时间戳差约 1.000s，
且两者 pid 不同。

### 定位
连接注册被 queueInLoop 投递到 sub loop，但 queueInLoop 只入队，
没有唤醒阻塞在 epoll_wait 的 owner 线程；owner 只能等 poll 超时
（kPollTimeoutMs = 1000）返回后才 doPendingFunctors。

### 修复（Day 13）
在 EventLoop 里创建 eventfd 并注册进 epoll（EPOLLIN），
queueInLoop 入队后往 eventfd 写 8 字节；owner 线程被唤醒后
读掉计数并执行任务；poll 超时可同时改回 -1。
另把“同线程直接执行、跨线程才入队”抽成 runInLoop。

### 验证（待 Day 13 完成）
同一 test：latency 从 ~1000ms 降到 0～1ms；
strace 中 accept4 与 EPOLL_CTL_ADD 时间戳差 < 5ms。
EOF

---

cat >> docs/debug-log.md <<'EOF'
## Day 13: 加了 eventfd 之后 CPU 直接吃满一根核，epoll_wait 立刻返回

### 现象
装完 eventfd 门铃、把 poll 超时改成 -1 之后，服务端空闲时 top 里 io 线程
CPU 100%；strace -c 显示 epoll_wait 每秒被调用几十万次，每次返回 1。
日志没有任何异常，业务"看起来正常"，只是整机风扇转起来。

### 定位
strace -f -tt -e trace=epoll_wait 看到同一个 epfd 反复返回
{events=EPOLLIN, data={fd=<wakeupFd>}}，但没有任何人 read 这个 fd。
原因：handleWakeup 里漏了 read，或者 read 写在了不会执行的分支里。
eventfd 是 LT：计数器非零 ⇒ EPOLLIN 恒就绪 ⇒ epoll_wait 立刻返回 ⇒
doPendingFunctors 没活 ⇒ 再 poll ⇒ 又立刻返回，形成纯用户态忙等，
表现和"while(true){}"完全一样。

### 修复
1) handleWakeup 里必须 read(wakeupFd_, &u64, 8)，读出即清零；
2) 一次 read 足够（读出累计计数并清零），不要 while 循环读到 EAGAIN；
3) 顺手确认：handleWakeup 只被 wakeupChannel_ 的读回调调用，
   而 wakeupChannel_ 一定 enableReading 过 —— 否则门铃根本不会响（另一个极端）。

### 验证
修复后 day13_wakeup_test 的空闲窗口里 top CPU ≈ 0%；
1 秒内 epoll_wait 只有进入时那一次 -1 阻塞，没有返回记录；
strace 里 write(8B) 与 read(8B) 成对出现，且 read 之后不再有该 fd 的事件。
EOF

---

cat >> docs/debug-log.md <<'EOF'
## Day 13: 定时器回调里重新注册下一次，只有第一次触发

### 现象
（Day 15 预演，今天在小测试里就复现了）
连接建立后注册了一个 100ms 定时任务，回调里重新注册下一次。
日志里只有第一枪，之后再也没有触发；连接本身正常收发，进程不崩、不报错。
把注册逻辑改成"任务里 runInLoop 再投一次"后，现象一模一样。

### 定位
在回调（也就是 owner 线程、doPendingFunctors 正在执行的那一批）里调用
queueInLoop，此时 isInLoopThread() == true，旧版实现不做 wakeup。
这一批执行完后 owner 回到 poll(-1)，没有人再踹门，新任务永久留在
pendingFunctors_ 里。case4（跨线程 1000 任务）全部通过，是因为
那批任务的生产者是主线程，走的是"跨线程 → 踹门"分支，
所以问题只在"自己投自己"时出现，伪装性极强。

### 修复
1) 增加 std::atomic<bool> callingPendingFunctors_，doPendingFunctors
   进入时置 true、退出时置 false（先置标志再 swap，顺序不能反）；
2) queueInLoop 的踹门条件改为
   if (!isInLoopThread() || callingPendingFunctors_) wakeup();
3) 保持 swap-once 语义（不改成 while 一直 drain），避免 Day 15 的定时器
   自注册导致 loop 永不回到 epoll_wait（那会造成整条线程"活着但不动"）。

### 验证
day13_runinloop_test：case3 nested-queued=1；
临时去掉 || callingPendingFunctors_ 后 case3 稳定为 0（500ms 超时），
而 case4 仍全绿 —— 这就是"只丢自己投的任务"的可复现实验；
TSan 下无 data race。
EOF
