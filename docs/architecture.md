# cpp-reactor-server 架构说明

> 更新时间：Day 9（单线程 Reactor 验收）
> 当前模型：**单线程 Reactor**。Day 10 起演进为「主从 Reactor + 线程池」，本文档随之更新。

## 1. 一句话模型

一个线程、一个 `EventLoop`、一个 epoll 实例、N 条连接；**所有 fd 的所有事件，都在同一个线程里串行处理**。

## 2. 模块职责与边界

| 模块 | 负责什么 | 明确不做什么 |
|:---|:---|:---|
| `EventLoop` | 驱动 `loop()`；持有 poller 与 fd→Channel 映射；`updateChannel/removeChannel` | 不存业务、不读数据、不认识 Acceptor |
| `EpollPoller` | 封装 `epoll_create1/epoll_ctl/epoll_wait`；把就绪 fd 反查成 `Channel*` | 不持有 `Channel`、不回调业务 |
| `Channel` | 「一个 fd + 我关心的事件 + 三类回调」的绑定 | 不 close fd、不读数据 |
| `Acceptor` | 建 listenfd、循环 `accept4`、把 connfd 交给上层 | 不创建连接对象、不读写 |
| `TcpConnection` | 一条连接的生命周期、读写、关闭；持有两块 Buffer | 不认业务协议 |
| `Buffer` | 每条连接私有的字节水池（读下标/写下标/预留头部） | 不知道 fd 是什么（只有 `readFd` 碰系统调用） |
| 业务（示例） | `MessageCallback` 里按 `\n` 切行、echo | 不碰 epoll、不碰 fd 关闭 |


## 3. 一次事件的完整流转（7 步，务必背下来）

1. `EventLoop::loop()` 进入死循环，每轮先清空 `activeChannels`。
2. `EpollPoller::poll(-1, activeChannels)` → `epoll_wait(epfd, events_, 1024, -1)` **阻塞**。
3. 内核把就绪事件写进 `events_` 数组；`events_[i].data.fd` 就是当初 `epoll_ctl ADD` 时填的 fd。
4. `poll()` 用 `channels_.find(fd)` 反查 `Channel*`，把 `{Channel*, revents}` 塞进 `activeChannels`。
5. `EventLoop` 遍历 `activeChannels`，逐个 `channel->handleEvent(revents)`。
6. `Channel` 按位分派：`EPOLLHUP|EPOLLERR` → `closeCallback_`；`EPOLLIN|EPOLLPRI|EPOLLRDHUP` → `readCallback_`；`EPOLLOUT` → `writeCallback_`。
7. 回调是 lambda，按 fd 的来源分两种：**listenfd** → `Acceptor::handleRead`（accept4 循环）；**connfd** → `TcpConnection::handleRead`（`readFd` → `MessageCallback` → `send`）。

> 注意第 4 步：**反查发生在 poll() 里，不在 EventLoop 里**。这是很多人画图时画错的地方。

## 4. 事件流转图

```mermaid
graph TD
    A["EventLoop::loop()"] --> B["EpollPoller::poll(-1, activeChannels)"]
    B --> C["epoll_wait(epfd, events_, 1024, -1)"]
    C -->|"n 个就绪事件"| D["channels_.find(events_[i].data.fd)"]
    D -->|"命中"| E["activeChannels.push_back({Channel*, revents})"]
    E --> F["for (auto& ac : activeChannels)"]
    F --> G["ac.channel->handleEvent(ac.revents)"]
    G -->|"EPOLLIN"| H["readCallback_()"]
    G -->|"EPOLLOUT"| I["writeCallback_()"]
    G -->|"EPOLLHUP / EPOLLERR"| J["closeCallback_()"]
    H -->|"listenfd"| K["Acceptor::handleRead()"]
    H -->|"connfd"| L["TcpConnection::handleRead()"]
    K --> K1["accept4 循环到 EAGAIN"]
    K1 --> K2["TcpConnection::create()"]
    K2 --> K3["连接表登记 + 注入回调 + connectEstablished()"]
    K3 --> K4["enableReading() → EPOLL_CTL_ADD"]
    L --> L1["Buffer::readFd() → readv"]
    L1 --> L2["MessageCallback（业务：按 '\n' 切行）"]
    L2 --> L3["TcpConnection::send()"]
    L3 -->|"一次发完"| L5["完成"]
    L3 -->|"发不完"| L4["outputBuffer + enableWriting()"]
    L4 --> I
    I --> M["TcpConnection::handleWrite()"]
    M -->|"缓冲清空"| M1["disableWriting()"]
    J --> N["TcpConnection::handleError()"]
    N --> O["handleClose()"]
    O --> P["channel_->remove() → EPOLL_CTL_DEL"]
    P --> Q["close(fd)"]
    Q --> R["closeCallback_ → 连接表 erase → 析构"]
```

## 5. 一次 echo 的时序（正常路径）

```mermaid
sequenceDiagram
    participant C as 客户端
    participant EL as EventLoop
    participant EP as EpollPoller
    participant CH as Channel
    participant TC as TcpConnection
    participant B as Buffer
    C->>EP: 数据到达，内核标记 connfd 可读
    EP->>EL: poll() 返回 [{Channel(connfd), EPOLLIN}]
    EL->>CH: handleEvent(EPOLLIN)
    CH->>TC: readCallback_() → handleRead()
    TC->>B: readFd(connfd) → readv（两段 iovec）
    B-->>TC: 可读字节增加
    TC->>TC: MessageCallback → findEOL 切行
    TC->>C: send(line)（发不完则进 outputBuffer 并注册 EPOLLOUT）
```

## 6. 关闭时序（顺序固定，不许换）

```mermaid
sequenceDiagram
    participant C as 客户端
    participant TC as TcpConnection
    participant EP as epoll
    participant S as EchoServer（业务）
    C->>TC: FIN（或本端 send 失败）
    TC->>EP: EPOLL_CTL_DEL(connfd)  ← 必须先摘
    TC->>TC: close(connfd)          ← 再关
    TC->>S: closeCallback_ → connections_.erase（身份校验）
    Note over TC: 最后一个强引用释放，析构
```

顺序理由：`close` 之后 fd 号立即可被内核复用，此时再做 `DEL` 会摘掉**新连接**的注册。

## 7. 背压（EPOLLOUT 的正确用法）

- `EPOLLOUT` **默认几乎一直就绪**（发送缓冲空就触发），所以只在“确实有数据发不出去”时才 `enableWriting()`。
- `send` 一次没发完 → 剩余字节进 `outputBuffer_` → 注册 `EPOLLOUT`。
- `handleWrite` 把缓冲发空 → **立刻** `disableWriting()`，否则 `epoll_wait` 立刻返回、空转烧 CPU。
- **业务顺序保证**：`outputBuffer_` 非空时不允许“直接 send”，新数据一律排队，防止乱序。

## 8. 今天刻意的取舍（已知限制 → 对应任务）

| 已知限制 | 为什么暂时不管 | 什么时候解决 |
| --- | --- | --- |
| 单线程，一个连接卡住全卡 | 先跑通模型，再扩 | Day 10–14 |
| 用 `\n` 当消息边界 | 人可读、`nc` 可测 | Day 17 换 4 字节长度前缀 |
| 没有超时/心跳，死连接不回收 | 需要定时器 | Day 15–16 |
| 业务在 EventLoop 线程里跑 | echo 足够快 | Day 14 丢线程池 |
| 无日志系统，只有 printf | 不影响正确性 | Day 18 / 后置 |

## 9. 如何验证这张图（strace 对齐）

```bash
strace -f -e trace=epoll_ctl,epoll_wait,accept4,readv,sendto,close \
       -o /tmp/arch.strace ./build/bin/echo_reactor
```

对照图中第 3–7 步逐条勾：

| 图上的箭头 | strace 里应出现 |
| --- | --- |
| `enableReading → EPOLL_CTL_ADD` | `epoll_ctl(4, EPOLL_CTL_ADD, 5, {events=EPOLLIN, ...})` |
| `epoll_wait 返回活跃 fd` | `epoll_wait(4, [{events=EPOLLIN, data={u32=5,...}}], 1024, -1) = 1` |
| `Acceptor::handleRead` | `accept4(3, ..., SOCK_NONBLOCK|SOCK_CLOEXEC) = 5` |
| `Buffer::readFd` | `readv(5, [{iov_len=1024}, {iov_len=65536}], 2)` |
| `echo 回写` | `sendto(5, "c01-#0001:...", 1411, MSG_NOSIGNAL, ...)` |
| `handleClose` | `epoll_ctl(4, EPOLL_CTL_DEL, 5, NULL) = 0` 然后 `close(5) = 0` |


## 10. 线程池（Day 10）

- 定位：`base/ThreadPool`，纯计算任务的执行器；不认识 socket / EventLoop / 业务协议。
- 结构：`deque<std::function<void()>>` + `mutex` + `condition_variable` + N 条 worker。
- 提交：`enqueue(task)` 返回 bool（受理/拒收）；`submit(f, args...)` 返回 `future`，值或异常都能拿回。
- 关停：`stop()` 置 `running_ = false` → `notify_all` → 队列排空后各 worker 退出 → `join`；`stop()` 幂等，析构自动调用。
- 临界区：锁只包住“碰队列”的几行；任务体在锁外执行（并发度 + 允许任务内再提交）。
- 边界铁律：
  1. 池线程不得直接操作 fd / Channel / TcpConnection；
  2. 结果回投必须经 owner EventLoop（Day 13 的 `runInLoop + eventfd`）；
  3. 绝不在 EventLoop 线程里 `future.get()`。
- 已知限制：队列无界（生产快于消费会涨内存，Day 14 压测后加有界 + 拒绝策略）；线程数固定，无动态扩缩容。


## 11. 主从 Reactor（Day 11）

- 当前形态：**1 个 base loop（主线程）+ N 个 sub loop（N 根线程）**，连接读写最终由 sub loop 承担（Day 12 接线）。
- `EventLoop`：一个 loop 一根线程，`threadId_` 构造时确定；跨线程调用直接 `abort`。
- `EventLoopThread`：在子线程栈上构造 `EventLoop`；`startLoop()` 等“就绪”才返回；`quit/join` 分离。
- `EventLoopThreadPool`：批量启动 N 个 sub loop，`getNextLoop()` 轮询分配，`stop()` 先全 quit 再全 join。

```mermaid
graph TD
    M["base loop（main 线程）"] --> P["EventLoopThreadPool"]
    P --> L0["sub-0 EventLoop<br/>epfd=X, epoll_wait"]
    P --> L1["sub-1 EventLoop<br/>epfd=Y, epoll_wait"]
    P --> L2["sub-2 EventLoop<br/>epfd=Z, epoll_wait"]
    M -.->|"getNextLoop() 轮询"| L1
```

| 规矩 | 原因 |
| --- | --- |
| 一个连接只属于一个 sub loop，永不迁移 | 迁移要动两套 `channels_` 与 Channel 注册，收益远小于风险 |
| 池只被 base 线程使用（`next_` 不加锁） | 分配动作天然在主线程，锁是多余的 |
| `stop()` 先全 quit 再全 join | 把 N × 1s 压成 1 × 1s |
| `stop()` 后 `loops_` 必须清空 | EventLoop 在 sub 线程栈上，线程退出后指针失效 |

- 已知债：`quit()` 后最多 1s 才退出（`epoll_wait` 超时 1000ms）。Day 13 用 `eventfd` 唤醒，把超时改回 `-1`。
- 已知债：还没有跨线程投递（`runInLoop/queueInLoop`）。Day 13 补，届时“池线程计算结果回投 owner loop”才成立。
- 下一步（Day 12）：主线程 `Acceptor` 接受连接，`getNextLoop()` 选 loop，把 connfd 的注册动作放到目标 loop 上执行。


## 12. 连接分配（Day 12）

- 分工：**base loop（主线程）只 `accept4`**；选中的 sub loop 负责该连接的全部读写与关闭。
- 分配：`EventLoopThreadPool::getNextLoop()` 轮询；`threadNum == 0` 时退回 base loop。
- 归属：连接创建后**永不迁移**；每张连接表只归一个 loop 线程所有。
- 投递：主线程用 `EventLoop::queueInLoop()` 把“建连接”送到目标 loop 的队列，
  owner 线程在每次 `epoll_wait` + 分发之后执行（`doPendingFunctors`）。
- 已知债：没有 `eventfd` 唤醒，新连接最坏延迟一个 poll 超时（1000ms）；Day 13 还。

```mermaid
graph TD
    A["Acceptor<br/>base loop / 主线程<br/>只做 accept4"] -->|"connfd"| B["getNextLoop()<br/>round-robin"]
    B --> Q["目标 loop 的<br/>queueInLoop 队列<br/>(mutex + vector)"]
    Q -->|"poll 超时后 drain"| L0["sub-0 EventLoop<br/>connMaps_[0]"]
    Q --> L1["sub-1 EventLoop<br/>connMaps_[1]"]
    Q --> L2["sub-2 EventLoop<br/>connMaps_[2]"]
    L0 -->|"create / EPOLL_CTL_ADD / close"| C0["属于自己的 TcpConnection 集合"]
    L1 --> C1["属于自己的 TcpConnection 集合"]
    L2 --> C2["属于自己的 TcpConnection 集合"]
```

| 规矩 | 原因 |
| --- | --- |
| 连接表跟着 loop 走，不跟着 TcpServer 走 | `erase` 释放最后一个 `shared_ptr`，析构必须在 owner 线程 |
| 外层 `map<EventLoop*, ConnectionMap>` 启动后只读 | 子线程才能无锁 `find`，没有 rehash 风险 |
| `create` + 注入回调 + `connectEstablished` 打包成一个任务 | 中间任何窗口都可能来事件（`EPOLLIN` 在 ADD 后立刻可能就绪） |
| 关停：停 accept → 投清表 → quit + join | 投递晚于 quit 就等于没投；连接会死在主线程 |
| `loop()` 退出前再 drain 一次 | 保证“投递早于 quit”的不变式成立 |

- 下一步（Day 13）：`eventfd` 唤醒 + `runInLoop`，把新连接延迟从 ~1000ms 降到 ~0ms。

---

## 13. 跨线程唤醒（Day 13）

- 门铃：每个 `EventLoop` 一个 `eventfd`，注册在**自己的** epoll 里。
- 唤醒通道是**普通 Channel**：`wakeupChannel_` 走同一条 `epoll_wait → handleEvent` 分发路径，没有旁路。
- 投递 API：`runInLoop`（同线程直调 / 跨线程入队 + 踹门）、`queueInLoop`（永远异步，必要时踹门）。
- `epoll_wait` 超时改回 `-1`：空闲零唤醒、零空转，全靠 eventfd 踹门。
- 不变式：任何让 loop「做事」或「退出」的跨线程动作，都必须 `wakeup()`。

```mermaid
sequenceDiagram
    participant M as main / base loop
    participant Q as sub loop 的任务队列
    participant E as sub loop 的 epoll
    participant S as sub 线程
    M->>Q: queueInLoop(task) 入队（锁内 push）
    M->>E: write(eventfd, 8B) 踹门
    E-->>S: epoll_wait(-1) 立即返回 EPOLLIN
    S->>S: handleEvent → handleWakeup → read(eventfd) 清零
    S->>Q: swap 出全部任务（锁外执行）
    S->>S: 逐个执行；callingPendingFunctors_ 期间新任务会再踹门
```

| 规矩 | 原因 |
| --- | --- |
| 入队 → 解锁 → 踹门，顺序不换 | 先踹门后入队会在"醒来时队列还空"的窗口丢任务 |
| `handleWakeup` 必须 `read` 一次 | 不读 → LT 恒就绪 → `epoll_wait` 空转 100% CPU |
| 一次 `read` 就够，不 while 循环 | eventfd 是"读出累计值并清零" |
| 跨线程投递一律 `runInLoop`，不手写 `if` | 同一个判断写十几次，一定有一次写反 |
| `doPendingFunctors` 一批就是一批（swap-once） | while drain 会被定时器自注册饿死 |
| 投递之后再访问 loop 一律禁止 | `wakeupFd_` 关闭后 fd 号会被复用 |

- 实测（3 个 io 线程）：投递延迟 **38µs**（Day 12：1000000µs）；accept→注册在 strace 下 1~3ms（ptrace 放大，原生与投递同量级）；关停 **0.8ms**（Day 11：1000ms）。
- 下一步（Day 14）：业务线程池。池里算完必须 `runInLoop` 回投给连接所属的 loop，不得直接操作连接。

---

## 14. 业务线程池（Day 14）

- 管道：**io 线程搬 → 池线程算 → `runInLoop` 回投 io 线程发**。
- 分界线只有一行：`std::string req = buf->retrieveAllAsString();`
  在 io 线程里拷贝，池线程从此看不到 `Buffer`。
- 池任务的捕获列表只允许三样：`req`（值）、`conn`（`shared_ptr`）、`ioLoop`（裸指针）。
- 业务回调是**纯函数**：`std::string(const std::string&)`，没有 `TcpConnection` / `Buffer` / `EventLoop`。
- 开关：`setBusinessThreadCount(0)` = 业务留在 io 线程（对照组）；`>0` = 进池。
- 已知限制：**同一连接的多请求（pipelining）不保证回包顺序**；Day 17 帧层解决。

```mermaid
sequenceDiagram
    participant IO as io 线程（连接 owner）
    participant B as Buffer（连接的成员）
    participant P as 业务池 worker
    participant Q as 本 loop 的任务队列
    IO->>B: readFd：把内核数据读进 Buffer
    IO->>B: retrieveAllAsString() 拷贝一份
    Note over IO: 分界线：之后只剩值语义
    IO->>P: enqueue([req, conn, ioLoop])
    P->>P: compute(req) → resp（不碰连接）
    P->>Q: ioLoop->runInLoop([conn, resp])
    Q-->>IO: 踹门 → doPendingFunctors
    IO->>B: conn->send(resp)（owner 线程才允许）
```

| 规矩 | 原因 |
| --- | --- |
| 池里不出现 `Buffer*` | `inputBuffer_` 会被 io 线程下一轮 `readFd` 改写；连接先关则 UAF |
| 池里不出现 `TcpConnection` 的写操作 | `outputBuffer_` / `epoll_ctl` 是 owner 线程独占状态 |
| 回投用 `runInLoop`，不用 `queueInLoop` | 语义是"我希望在这个 loop 上做"，同线程直调也成立 |
| 回投后必须判 `connected()` | 算的几毫秒里对端可能已经关了 |
| 池大小按业务类型定 | 等待型 `≫` 核数；计算型 `≈` 核数 |
| 关停顺序：停接入 → 停池（排空）→ 清表 → quit+join | 池排空时回投的发送任务必须排在清表任务之前 |

- 实测（8 连接 × 300 轮 × 64B，业务 5ms，`-O2` 构建，8 核 WSL2）：

| 组 | io | biz | 并发 | QPS | p50 | p99 | 判定 |
| --- | --- | --- | --- | --- | --- | --- | --- |
| A | 2 | 0 | 8 | 356 | 16.97ms | 34.47ms | PASS |
| B | 2 | 6 | 8 | 1090 | 5.85ms | 11.15ms | PASS |
| C | 4 | 0 | 8 | 721 | 11.12ms | 11.60ms | PASS |
| D | 4 | 6 | 8 | 1085 | 5.84ms | 11.11ms | PASS |

- 结论：业务留 io 线程时容量 = `ioThreads / W`；进池后容量 = `bizThreads / W`，
  再加 io 线程无效（B ≈ D）—— 瓶颈在池，不在 io。
- 下一步（Day 15）：`TimerQueue`（最小堆），为心跳与超时提供"到点执行"的能力。

---

## 15. 定时器（Day 15）

- 每 `EventLoop` 一个 `TimerQueue`：一个 `timerfd` + 一个最小堆（`when` 升序，同刻按 `id`）。
- `timerfd` 是普通 `Channel`，注册在该 loop 的 epoll 上；到点走 `epoll_wait → handleEvent → handleRead`。
- 没有 `sleep`、没有定时器线程、没有轮询超时；堆顶变化就 `timerfd_settime`。
- `addTimer / cancel` 只允许 owner 线程；跨线程先 `runInLoop`。
- `cancel` 是 `TimerId` + 惰性删除：标记 `cancelled`、从 map 摘除、堆顶清理；已取消不触发。
- 周期项先重排下一次再执行回调：回调里 `cancel(id)` 取消的是下一次，不是已经发生的这一次。
- 定时器不自动跟随连接生命周期：连接关闭要 `cancelTimer`，或回调只捕获 `weak_ptr`。

```mermaid
sequenceDiagram
    participant U as 调用方（owner 线程）
    participant TQ as TimerQueue（heap + map）
    participant FD as timerfd（本 loop 的 epoll）
    participant K as 内核
    U->>TQ: runAfter(0.05, cb) / addTimer
    TQ->>TQ: push_heap；timers_[id] = timer
    TQ->>FD: timerfd_settime(最早 when)
    K-->>FD: 到点 → EPOLLIN
    FD->>TQ: handleRead → read(timerfd) 清计数
    TQ->>TQ: 弹出 when <= now；周期项先 rearm 下一次
    TQ->>U: 执行 cb（仍在 owner 线程）
    TQ->>FD: rearm 到新堆顶 / 空堆 disarm
```

| 操作 | 堆 | map | timerfd |
| --- | --- | --- | --- |
| `addTimer` | `push_heap` | 插入 `id -> Timer` | 重新指向堆顶 |
| `cancel` | 旧节点留作惰性删除 | 摘除 | 重新指向新堆顶 |
| 到期 | pop 到期项 | 一次性摘除 / 周期保留 | 重排后重新指向堆顶 |
| 堆空 | 空 | 空 | 设 0 disarm |

已知限制：

- 取消的堆节点要等到期才释放；大量"注册很久、提前取消"的定时器会造成堆内存滞留（Day 18 可按需做定期重建或索引堆）。
- 周期下限 1ms；不保证实时精度，loop 被慢回调阻塞时定时器会延迟。
- 回调抛异常会被捕获并打印，不终止 loop；回调内部仍应自己保证不长时间阻塞。

---

## 16. 心跳与空闲超时（Day 16）

- 应用层心跳：客户端 `ping\n`，服务端在 `TcpServer::onMessage` 的 G0 最前面拦截，
  直接回 `pong\n`，不进入 computeCallback_ / 业务线程池。
- 活跃时间：`TcpConnection::lastActiveTime_`（steady_clock），只在 `handleRead`
  的 `n > 0` 分支更新；send / pong / handleWrite 不更新。
- 超时驱动：每个 EventLoop 在 start() 时注册一个 `runEvery(check)` 扫描器，
  check = clamp(timeout/4, 50ms, 1s)；只扫描自己这个 loop 的 `connMaps_[io]`。
  扫描回调在 owner 线程执行，读 lastActiveTime_ 不需要锁。
- 关闭路径：扫描器收集超时连接 → `conn->shutdown()` → `handleClose()` 原有路径
  （EPOLL_CTL_DEL → close → closeCallback_ 里 erase 连接表并通知上层）。
- 边界：今天的 ping/pong 是临时文本协议，无分帧；半包/粘包留到 Day 17 的长度前缀帧层。
  超时关闭是立即关闭，不排空 outputBuffer（Day 18 可做优雅关闭）。

```mermaid
flowchart LR
    subgraph IO["io EventLoop 线程"]
        R["handleRead(): 收到字节<br/>lastActiveTime = now"] --> M["TcpServer::onMessage"]
        M -->|"ping\n"| P["conn->send(pong\n)"]
        M -->|其它| B["业务 / 业务线程池"]
        T["runEvery(check) 扫描器"] --> S["onHeartbeatTimer(io)<br/>遍历 connMaps_[io]"]
        S -->|"now - lastActive >= timeout"| V["victims 收集"]
        V --> C["conn->shutdown()"]
        C --> H["handleClose()<br/>DEL → close → closeCallback"]
        H --> E["连接表 erase + 上层 offline"]
    end
```

---

## 17. 长度前缀帧与 TLV（Day 17）

### 17.1 三层职责
- 连接层：TcpConnection 管 fd、inputBuffer_、读写与关闭；handleRead 读到字节后刷新 lastActiveTime_。
- 协议层：Protocol.h/.cpp 只负责线上格式的编码、解码与边界校验，不认识 socket / EventLoop。
- 分派层：TcpServer::onMessage 先拆帧，再按 TLV 分派；心跳在 io 线程处理，Data 走业务回调/线程池。

### 17.2 线格式
- 帧：4 字节大端 uint32 length + length 字节 payload。
- length 只表示 payload 长度，不包含自身 4 字节；取值范围 3..65536。
- payload 是至少一个完整 TLV，必须刚好铺满 length 字节。
- TLV：Type 1 字节 + Len 2 字节大端 + Value；Len 只表示 Value 长度。
- 单 TLV 的 Value 最大 65533 字节（65536 - 3）。
- Type：0x01 Ping、0x02 Pong（Len 必须为 0）、0x10 Data；未知 Type 结构合法时忽略。
- 十六进制示例：
  Ping  = 00 00 00 03 01 00 00
  Pong  = 00 00 00 03 02 00 00
  Data "hi" = 00 00 00 05 10 00 02 68 69

### 17.3 解码状态机
- kFrame：完整帧通过校验，retrieve(4 + length)，返回 fields。
- kNeedMore：合法帧尚未到齐，不消费任何字节，等下一次 EPOLLIN。
- kProtocolError：非法长度/TLV/控制字段，不消费、不派发，由调用方关连接。
- 校验顺序：4 字节头 → N 范围 → 正文是否到齐 → payload 内每个 TLV 的 Len 与剩余量 → 控制字段语义。
- 结构校验整帧通过后才消费和派发，异常帧不会产生半个包的副作用。

### 17.4 onMessage 分派流程
- while 循环连续拆完当前 Buffer 中能拆的帧；只有 kNeedMore 或错误才退出。
- kNeedMore：保留剩余字节，等下次 handleRead。
- kProtocolError：protocolErrors_++、打印 [protocol] reject、conn->shutdown()、return。
- Ping TLV：heartbeatPings_++，在 io 线程 encode Pong 帧并 conn->send；不进业务池。
- Data TLV：拷贝 Value 成 std::string，走 computeCallback_ → 业务池 → runInLoop → conn->send(encodeFrame(Data, resp))。
- Pong/未知 Type：忽略语义；没有 computeCallback_ 时 Data 不处理。
- Day17 起旧 messageCallback_ 不再被 onMessage 调用，Day16 的裸 ping\n 文本协议不再兼容。

### 17.5 心跳与计数
- 帧拆分改变，Day16 的 lastActiveTime_ 更新点和 onHeartbeatTimer 扫描器不变。
- heartbeatPings_ 统计合法 Ping TLV；framesReceived_ 统计完整帧；protocolErrors_ 统计协议错误。
- msgReceived_/msgSent_ 按 Data TLV 和对应响应统计。
- 协议错误和心跳超时都走 shutdown → handleClose → remove/close/closeCallback 的统一关闭路径。

### 17.6 已知限制
- 不保证业务线程池并发处理多个 Data 时的响应顺序；需顺序应在业务层带序号。
- 没有校验和、版本协商、压缩、加密、自动重同步；坏帧直接关连接。
- 64KB 上限只限制单帧解析与内存边界，不解决 slowloris；lastActiveTime_ 仍是字节级。
- 业务响应超过编码上限时当前策略是记录日志并丢弃响应，不发送裸响应。