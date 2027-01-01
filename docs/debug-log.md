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

---

## Day 14: 开启业务池后，客户端断开瞬间 abort，栈在 ~Channel → removeChannel

### 现象
biz=3 时单次 nc 回显正常，客户端 1 秒后退出发送 -> 
[FATAL] EventLoop(epfd=6) used from wrong thread
current=业务池 tid, owner=io tid，Aborted。

### 定位
池任务的闭包同时被外层、内层各捕获一份 conn。内层任务在 io 线程执行完先释放；
外层随即退出，成为最后一份引用 → ~TcpConnection 在池线程执行 →
~Channel → removeChannel → assertInLoopThread → abort。
与 Day 12 的"析构错线程"同源，只是这次错在"池任务比连接活得久"。

### 修复
把 conn move 进回投闭包（或回投后立即 conn.reset()），保证最后一份引用
随任务回到 io 线程销毁。

### 验证
同一命令复跑 10 次无 FATAL；gdb bt 确认析构发生在 io 线程。

---

## Day 14: 开启业务池后 nc 收不到回显，服务端日志却一切正常

### 现象
printf 'hello\n' | nc -q 1 9300 无任何输出；服务端 [compute] 正常，
[conn] closed 出现在 [compute] 之后、回投发送之前。

### 定位
nc 在 stdin EOF 后立刻 shutdown(SHUT_WR)，服务端 readFd 返回 0，
handleRead 把它当成"连接结束"直接 handleClose → close(fd)；
业务池 5ms 后算完，回投时 connected()==false，send 被跳过。

### 修复（测试侧）
用不会半关闭的客户端（day14_bench / { printf; sleep 2; } | nc）验证。
服务端侧的正确语义是"FIN 只是对端写端关闭，响应发完再 close"，
留到 Day 16 半关闭/心跳处理。

### 验证
{ printf 'hello\n'; sleep 2; } | nc 127.0.0.1 9300 → 正常回显。

---

cat >> docs/debug-log.md <<'EOF'
## Day 14: 开启业务线程池后，并发压测偶发 mismatch，ASan 报 heap-use-after-free

### 现象
6 连接 × 50 轮流水线压测，biz=6 时偶发 mismatch（每次 1~5 条），
服务端不崩、日志无异常；把 biz 设回 0（业务留在 io 线程）就 100% 通过。
换成 ASan 构建后，退出时偶发：

  AddressSanitizer: heap-use-after-free
  #0 reactor::Buffer::readableBytes() const
  #1 reactor::Buffer::retrieveAllAsString()
  #2 reactor::TcpServer::onMessage(...) lambda

### 定位
第一版把 Buffer* 直接捕获进池任务，在池线程里调 retrieveAllAsString()。
Buffer 是 TcpConnection 的成员（inputBuffer_）：
  ① io 线程下一轮 handleRead → readFd 会同时改同一块内存（readerIndex_/
     writerIndex_ 也在变），池线程读到"半新半旧"的字节 → mismatch；
  ② 对端先关时，连接析构、inputBuffer_ 释放，池任务才醒 → UAF。
TSan 下同一现象表现为 data race，栈一边是 Buffer::readFd，一边是池线程的
std::string 构造。

### 修复
把"搬"和"算"分界线钉死在 io 线程里：
  std::string req = buf->retrieveAllAsString();   // io 线程，拷贝一份
  然后把 req（值语义）move 进池任务；池里不再出现 Buffer*/TcpConnection*。
回投用 ioLoop->runInLoop(...)，并在发送前判 conn->connected()。

### 验证
同一压测（6×50、1400B、biz=6）mismatch=0，ASan 干净；
把"拷贝"那一行改回传 Buffer*，mismatch 与 UAF 都能复现。
EOF

---
## Day 14: 开启业务线程池后，短连接风暴必崩，栈在 ~Channel → removeChannel

### 现象

`biz=6`、400 条 `nc -q 0` 短连接、100 并发冲击时，服务端必崩：

  [1]+ Aborted (core dumped)

日志末尾：

  [conn] closed fd=11 epfd=8 tid=140737140987584
  [biz ] fd=11 offline peer=127.0.0.1:59890
  [compute] first call on tid=140737232414400
  [FATAL] EventLoop(epfd=8) used from wrong thread
          current : 140737232414400     ← 业务池线程
          owner   : 140737140987584     ← 该连接的 io 线程

同一配置下单条连接回显正常，只有并发/短连接才复现。

### 定位

第一步，三分对照锁定范围（都用 ASan 构建，跑同一轮风暴）：

  biz=0（业务留 io 线程）  → FATAL=0
  biz=6, 业务 0ms          → FATAL=1
  biz=6, 业务 5ms          → FATAL=1

有池任务就崩、没有就不崩 → 问题在“池任务持有连接”这条路径。

第二步，gdb 拿栈：

  #5 EventLoop::assertInLoopThread
  #6 EventLoop::removeChannel
  #7 Channel::remove
  #8 Channel::~Channel
  #11 unique_ptr<Channel>::reset

再往下一帧就是 TcpConnection::~TcpConnection。同时注意到：崩掉的那条连接
始终没有打印 [day8] ~TcpConnection（这行打在析构末尾），说明析构在前面的
channel_.reset() 里就中止了。

结论：连接的析构发生在业务池线程，而不是它的 owner（io 线程）。
~TcpConnection → channel_.reset() → ~Channel → loop_->removeChannel()
→ assertInLoopThread() → abort。

### 根因

连接对象的最后一个 shared_ptr 被业务池任务持有并释放。

初始写法是池任务按值捕获 conn：

  bizPool_->enqueue([this, conn, ioLoop, req = std::move(req)]() mutable { ... });

连接被关闭时，连接表里那份被 erase，池任务那份就成了最后一份引用。
即使把 conn move 进回投闭包：

  ioLoop->runInLoop([this, conn = std::move(conn), resp = std::move(resp)](){ ... });

仍然会崩：std::function 的构造、任务队列的搬运、实现内部的拷贝，任何一个
环节都可能在池线程短暂持有一份引用，而它恰好成为最后一份。也就是说，
“最后一份引用一定回到 io 线程”这件事，靠 move 是保证不了的。

### 修复

池任务不再持有强引用，只保留 weak_ptr；保活只由连接表负责：

  std::weak_ptr<TcpConnection> weakConn = conn;
  bizPool_->enqueue([this, ioLoop, weakConn, req = std::move(req)]() mutable {
      std::string resp = computeCallback_(req);
      ioLoop->runInLoop([this, weakConn, resp = std::move(resp)](){
          if(auto c = weakConn.lock()){          // 连接还活着才发
              if(c->connected()) c->send(resp);
              msgSent_.fetch_add(1, std::memory_order_relaxed);
          }
          // lock 失败 = 连接已关，丢弃响应（正确行为）
      });
  });

顺带把 queueInLoop 的 push_back(cb) 改成 push_back(std::move(cb))，
减少一次闭包拷贝（次要，不是根因）。

### 验证

  storm() { seq 1 400 | xargs -P 100 -I{} sh -c 'printf "x\n" | timeout 3 nc -q 0 127.0.0.1 9300 >/dev/null 2>&1'; }
  for i in 1 2 3; do
    ./build/bin/day14_echo_server 9300 2 6 0 >/tmp/v$i.log 2>&1 & p=$!
    sleep 0.5; storm; sleep 1; kill $p 2>/dev/null; wait $p 2>/dev/null
    printf 'run %d: FATAL=%s dtor=%s\n' "$i" \
       "$(grep -c FATAL /tmp/v$i.log)" "$(grep -c '~TcpConnection' /tmp/v$i.log)"
  done

结果：

  run 1: FATAL=0 dtor=400
  run 2: FATAL=0 dtor=400
  run 3: FATAL=0 dtor=400

400 条连接、400 次析构、零 abort，且 ASan 无 ERROR 输出 → 说明析构都发生在
owner 线程，也没有内存错误。

### 复盘（规矩）

1. 池任务里不出现连接对象的强引用；要观察就用 weak_ptr。
2. “连接只属于一个 loop”这条契约，靠“唯一 owner 是连接表”来结构性地保证，
   而不是靠“我 move 了”。
3. 析构也是改独占状态（~Channel 会 epoll_ctl），所以“最后一口气”必须咽在
   owner 线程。
4. 短连接风暴是这类 bug 的最佳放大器：单条连接几乎永远看不出来。

---

## Day 14: 压测 QPS 上不去，加连接数只涨 p99 不涨吞吐

### 现象
8 连接时 QPS=1148；加到 32 连接，QPS 还是 1149，p50 从 6.8ms 涨到 27.3ms，
p99 涨到 38ms。top 里 io 线程很闲、池线程也不忙（睡眠型业务），CPU 都不是瓶颈。

### 定位
用容量公式对比：
  池容量 = bizThreads / 单任务耗时 = 6 / 0.005 = 1200 QPS
  实测 1148 ≈ 容量 → 池是瓶颈。
旁证：grep 'biz stats' 服务端停止日志，rejected=0、peakPending 不大，
说明不是"队列爆炸"，而是稳态吞吐被 6 个并发的容量卡住；
Little's law 也对得上：QPS x p50 = 1148 x 0.0068 ≈ 7.8 ≈ 8 条连接。

### 修复 / 结论
这不是 bug，是配置与业务耗时共同决定的上限：
1) 等待型业务（sleep/RPC/IO）按"目标并发"配池，本例 24 线程 → QPS 4507；
2) 计算型业务按核数配，超过核数只会互相打断；
3) io 线程数对吞吐无效（io=2 与 io=4 的 QPS 分别是 1148 / 1152）——
   验证了"瓶颈在池不在 io"。
4) 过载时池队列无界，延迟会无限增长，属于下一步要加的背压（Day 18）。

### 验证
biz 6 → 12 → 24：QPS 1149 → 2302 → 4507，近似线性；
conns 32 固定、biz 固定时，加 io 线程 QPS 不变。

---

## Day 15: timerfd 到期后既不 read 也不 rearm，epoll_wait 立刻返回，CPU 100%

### 现象
正常实现下 day15_timer_test 的 7 条判据全部 PASS，CPU 接近 0。
把 TimerQueue::handleRead() 临时改成不 read、直接 return（或同时去掉
runExpired() 末尾的 rearmTimerFd()）后，测试不再打印 [RESULT]，
进程主线程在 top 中为 R、%CPU 接近 100；
strace -c -p <pid> 显示 epoll_wait 调用数暴涨，且没有 read(timerfd) = 8。
恢复代码后 CPU 回到 0，7 条判据恢复 PASS。

### 定位
timerfd 是 LT：到期后 ticks 没被清零，fd 就一直可读。
关键区别：timerfd 的 ticks 有两条清零路径：
  1) read(timerfd) 读走到期计数；
  2) timerfd_settime() 重新武装/解除武装时也会重置 ticks。
因此只删 read、保留 rearmTimerFd() 时不会空转——rearm 里的 settime 已经清了 tick；
必须让 read 和 rearm 都不发生，tick 才会一直保留，epoll_wait 每次都立刻返回 → 空转。
不能照搬 eventfd 的结论：eventfd 只有 read 能清计数。

### 修复
handleRead() 必须 read 8 字节（EINTR 时重试），再 runExpired()；
runExpired() 结束后 rearmTimerFd() 指向新的堆顶（或 disarm）。
两条清零路径都保留，不要依赖其中一条。

### 验证
恢复后同一 5 秒窗口 top 的 %CPU 回到 0 附近；
strace 中每次到期对应一次 read(timerfd) = 8；
day15_timer_test 仍然 7 条 PASS。

## Day 15: 周期定时器在回调里 cancel 自己后，仍然继续触发

### 现象
runEvery(30ms) 在回调里第 3 次 cancelTimer(periodicId)，日志出现第 4、5 次 tick。

### 定位
runExpired() 里先执行回调、再判断 interval 重新入堆；回调中的 cancel 已经把
timer 从 map 摘除并标记 cancelled，但回调返回后代码又 push 回去，
下一次触发时未检查 cancelled。

### 修复
周期项在回调前先计算下一次 when 并 pushTimer；回调后不再重新入堆。
runExpired 弹出后仍检查 `cancelled` 与 map 中是否存在。

### 验证
day15_timer_test：periodic tick 恰好 3 次；grep -c 'UNEXPECTED' 为 0。

---

## Day 16: 空闲扫描时边遍历连接表边 shutdown，ASan 报 heap-use-after-free

### 现象
静默客户端连接后，服务端心跳扫描回合一到，进程报
"AddressSanitizer: heap-use-after-free"，调用栈落在
std::_Rb_tree_increment / TcpServer::onHeartbeatTimer。
去掉 ASan 后有时能跑过，有时直接 Segmentation fault。

### 定位
onHeartbeatTimer() 用 range-for 遍历 connMaps_[ioLoop]，
命中超时连接时在循环体里直接 conn->shutdown()；
shutdown → handleClose → closeCallback_ 里
it->second.erase(c->fd()) 把当前 map 节点删掉。
循环回到头部执行 ++it 时，迭代器已失效 → 读已释放的 map 节点。

### 修复
遍历阶段只收集 std::vector<std::shared_ptr<TcpConnection>> victims；
range-for 结束后再遍历 victims 调 shutdown()。
victims 持有 shared_ptr，保证"决定关闭"到"真正关闭"之间对象存活；
关闭前再判一次 conn->connected()，防止被别的路径先关。

### 验证
同一静默客户端用例在 ASan 下不再报 heap-use-after-free；
day16_heartbeat_check.sh 输出 [RESULT] PASS；
服务端日志顺序为 idle timeout → [conn] closed → [conn] offline。

---

## Day 17：删掉 TLV 内层 Len 边界检查，ASan 报 heap-buffer-overflow

### 现象
外层长度 3、payload 为 `10 FF FF`（Data TLV 声称 Value 长 65535，实际没有 Value）的
客户端发到 ASan 构建的 day17_framing_server，进程报
"AddressSanitizer: heap-buffer-overflow"；栈在 decodeFrame 里构造 std::string 时读越界。
去掉 ASan 后有时打印乱码、有时 Segmentation fault，但外层长度检查完全通过。

### 定位
decodeFrame 先确认 N=3 在 [3, 65536] 内且 Buffer 有 4+3 字节，进入 TLV 循环后
读 Len 后只用了 uint16_t，没有任何 "Len <= payload 还剩多少" 的校验。
std::string(payload + offset, valueLength) 从 7 字节 Buffer 的 value 位置往后读 65535 字节，
越过 vector 的堆分配边界。外层长度保护的是整块 payload，不保护内层 TLV 的 Len。

### 修复
在构造 Value 之前检查 static_cast<size_t>(valueLength) <= n - offset
（offset 已推进过 3 字节 TLV 头；n 是外层 payload 长度，不是 Buffer 总可读量）。
失败返回 DecodeStatus::kProtocolError；TcpServer 记录 protocolErrors_、日志含 reason、
调用 conn->shutdown() 走统一关闭；整个帧不消费、不派发任何 TLV。

### 验证
临时注释守卫可稳定复现 ASan heap-buffer-overflow；恢复后同一输入被拒并关闭：
[protocol] reject ... reason=TLV value length 65535 exceeds remaining payload 0
day17_protocol_test 的 reject-tlv-length-overflow 与
scripts/day17_framing_check.py 的 reject and close: inner TLV len 0xffff > remaining payload 均 PASS。

---

## Day 18：关闭心跳超时后，压测统计不打印，服务端日志无法交叉核对

### 现象

`heartbeatSec=0` 的 `-O2` 压测构建中，客户端正常完成，输出 `RESULT PASS`，服务端也正常处理请求；但服务端 `stop()` 后执行：

```bash
grep -E '\[protocol\] stats|\[heartbeat\] stats' /tmp/day18_server.log
```

没有任何输出。日志里缺少 `frames=... errors=...` 与 `timeout=... pings=... idleClosed=...`，因此无法用服务端完成帧数核对客户端自报的 `sent/ok`。这不是服务端崩溃或协议解析失败，而是统计观测缺失。

### 最小复现

环境：WSL2 Ubuntu 24.04.4 LTS，x86_64，g++ 13.3.0，`build-none`（`-O2`，无 sanitizer）。

```bash
cmake -S . -B build-none -DREACTOR_SAN=none
cmake --build build-none -j"$(nproc)"
```

终端 A（必须等 `runSeconds` 到点自然退出；按 Ctrl+C 不会执行 `stop()`）：

```bash
./build-none/bin/day17_framing_server 9417 2 0 30 2 | tee /tmp/day18_server.log
```

终端 B：

```bash
python3 scripts/day18_load.py --port 9417 --conns 16 --rate 500 \
  --duration 5 --warmup 1 --payload 64 --timeout-ms 2000
```

客户端预期 `sent=2500 ok=2500 timeout=0`、`RESULT PASS`；此时 `grep` 两条 stats 无输出。

### 定位过程与证据

1. 先确认服务端确实已经自然退出，不是还在运行或统计尚未打印；`/tmp/day18_server.log` 非空，客户端请求也确实完成。
2. 查 `stop()` 源码：

```bash
grep -n '\[protocol\] stats\|\[heartbeat\] stats' src/net/TcpServer.cpp
grep -nA45 'void TcpServer::stop' src/net/TcpServer.cpp
```

两行 `printf` 都位于同一个 `if` 内：

```cpp
if (heartbeatTimeout_ > 0.0) {
    std::printf("[heartbeat] stats: timeout=%.2fs pings=%llu idleClosed=%llu\n", ...);
    // Day17 新增的打印被放进了这个分支
    std::printf("[protocol] stats: frames=%llu errors=%llu\n", ...);
}
```

3. Day18 为了关闭空闲扫描，传入 `heartbeatSec=0`，`heartbeatTimeout_` 为 0，因此整个分支被跳过；`heartbeatSec>0` 时同一份代码又能打印。对照行为把问题定位到打印的条件，而不是 `framesReceived_` / `protocolErrors_` 计数或协议路径。

### 根因

Day17 把 `[protocol] stats` 的打印放进了 Day16 原有的 `if (heartbeatTimeout_ > 0.0)` 里。打印统计不应该依赖是否启用心跳扫描：`heartbeatSec=0` 是合法的性能实验配置，正需要打印 `timeout=0.00s pings=0 idleClosed=0` 以及协议帧计数。

### 修复

在 `TcpServer::stop()` 中只移除包住两条 `printf` 的 `if (heartbeatTimeout_ > 0.0)`，让 `[heartbeat] stats` 和 `[protocol] stats` 始终打印。**不要改** `setHeartbeatTimeout()` 和扫描器注册处的判断，也不要改变零超时的语义。

### 回归验证

重新 `cmake --build build-none -j"$(nproc)"`，按最小复现命令重跑并等自然退出：

```bash
grep -E '\[protocol\] stats|\[heartbeat\] stats' /tmp/day18_server.log
```

实际输出：

```text
[heartbeat] stats: timeout=0.00s pings=0 idleClosed=0
[protocol] stats: frames=3000 errors=0
```

`frames=3000 = rate 500 × (warmup 1s + duration 5s)`，与 500 条预热 + 2500 条正式请求吻合；`errors=0`。修复只移动日志打印，不改变协议处理、心跳扫描或业务线程池路径；原有 `day17_protocol_test` 与 `day17_framing_check.py` 的通过结论不受影响。