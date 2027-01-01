# cpp-reactor-server

一个从零实现的 C++17 Linux `epoll` Reactor 网络服务器，用于学习 Linux 系统编程、事件驱动并发与二进制协议，目标方向是嵌入式 Linux 应用 / 系统。

> 项目驱动学习，拒绝只输入不输出。  
> 每天一个 GitHub commit，用输出倒逼输入。

---

## 项目目标

- 从零实现基于 `epoll` 的 Reactor 网络服务器
- 掌握 Linux 用户态系统编程：socket、epoll、eventfd、timerfd、非阻塞 IO、线程同步
- 理解事件驱动 Reactor、主从线程模型、定时器与心跳、跨线程任务回投
- 用长度前缀划分消息边界，用 TLV 承载可扩展字段，为设备接入、状态上报、控制命令等二进制协议打基础
- 通过 ASan / UBSan / TSan、单元测试和可复现的压测数据验证实现
- 目标：为嵌入式 Linux 应用 / 系统方向的实习积累能讲清原理、能现场定位问题的项目经历

---

## 与嵌入式方向的关系

本项目是 **Linux 用户态的系统编程 / 网络并发项目**，不是 MCU 裸机、RTOS 或内核驱动项目；但它练的是嵌入式 Linux 应用 / 系统岗位同样会追问的用户态基本功：

- **系统调用与 fd**：`epoll_wait`、`accept4`、`readv`、`send(..., MSG_NOSIGNAL)`、`eventfd`、`timerfd`、非阻塞 IO，以及 `EPOLL_CTL_DEL → close → 回调` 的 fd 生命周期和关闭顺序。
- **内存与对象生命周期**：用 RAII 和 `shared_ptr / weak_ptr` 管理连接对象，排查过遍历连接表时 `erase` 导致的 heap-use-after-free。
- **并发模型**：一条连接固定归属一个 io 线程；跨线程不直接碰连接，而是 `runInLoop / queueInLoop` + `eventfd` 投递；耗时业务进线程池，结果回投 owner 线程。
- **二进制协议与字节序**：4 字节大端长度前缀、TLV 的 1 字节 Type / 2 字节大端 Len、`ntohl`、边界校验、半包 / 粘包处理。其解析思路可迁移到串口、CAN 等二进制帧协议；本项目本身尚未接入这些硬件总线。
- **调试与验证**：GDB、ASan、UBSan、TSan、strace、tcpdump，以及针对恶意长度的单元测试。

**当前边界**：测试环境为 x86_64 WSL2 上的 Ubuntu，尚未做 ARM 交叉编译、开发板实测、内核驱动、设备树、UART / I2C / SPI / CAN；不把本项目包装成板级或驱动经验。

---

## 当前进度

> 更新时间：2027-01-01　｜　当前阶段：**Day 1–18 已完成，项目进入收尾**

- [x] 阻塞 TCP echo server（Day 1）
- [x] 非阻塞 + epoll LT echo server（Day 2–3）
- [x] 单线程 Reactor：`EventLoop`、`EpollPoller`、`Channel`、`Acceptor`、`TcpConnection`、`Buffer`（Day 4–9）
- [x] `ThreadPool` 与业务线程池（Day 10、Day 14）
- [x] `EventLoopThread`、主从 Reactor、新连接轮询分配（Day 11–12）
- [x] `runInLoop / queueInLoop` + `eventfd` 跨线程唤醒（Day 13）
- [x] 最小堆 `TimerQueue` + `timerfd`（Day 15）
- [x] 应用层心跳与空闲超时（Day 16）
- [x] 4 字节长度前缀分帧、TLV payload、半包 / 粘包 / 异常长度处理（Day 17）
- [x] Day 18：开环定速压测、CPU / 单变量瓶颈定位、测量口径反例与 README 收尾

> **协议兼容性说明**：Day 17 已将线上协议切换为“长度前缀 + TLV”。Day 12–16 的裸字节 echo 示例、Day 16 的裸文本 `ping\n` 心跳都是历史阶段代码，不能与 Day 17 的服务端互通；当前验收使用 `day17_*`。

---

## 技术栈

- 语言：C++17
- 构建：CMake
- 平台：Ubuntu / WSL2（Linux 用户态，x86_64）
- 网络：Linux socket、epoll、eventfd、timerfd、非阻塞 IO
- 并发：pthread / std::thread、互斥锁、条件变量、原子变量
- 系统编程：文件描述符生命周期、内存与对象生命周期、字节序、非阻塞读写、信号处理
- 调试：GDB、Valgrind、ASan、UBSan、TSan、strace、tcpdump
- 测试：netcat、Python 3、自定义 C++ 验收 / 压测程序

---

## 编译与运行

以下命令都在仓库根目录执行。

### 环境依赖

```bash
sudo apt install build-essential cmake gdb valgrind netcat-openbsd python3 strace tcpdump
```

### 编译

项目用 `REACTOR_SAN` 区分构建用途：

```bash
# 功能 / 内存错误：ASan + UBSan
cmake -S . -B build -DREACTOR_SAN=asan
cmake --build build -j"$(nproc)"

# 纯性能构建：无 sanitizer，-O2；压测必须用这一套
cmake -S . -B build-none -DREACTOR_SAN=none
cmake --build build-none -j"$(nproc)"

# 可选：数据竞争检查
cmake -S . -B build-tsan -DREACTOR_SAN=tsan
cmake --build build-tsan -j"$(nproc)"
```

可执行文件输出在 `build/bin/`、`build-none/bin/`、`build-tsan/bin/`。

### 当前协议快速验证（Day 17）

终端 A 启动带帧协议和心跳的服务端：

```bash
./build/bin/day17_framing_server 9417 2 2.0 60 2
# 参数：[port] [ioThreads] [heartbeatSec] [runSeconds] [bizThreads]
# [bizThreads] 可选，默认 2；第 5 个参数是 Day 18 为线程池对照加的压测参数
# runSeconds=60：60 秒后自动停止并打印统计；0=常驻
```

终端 B 用 Python 标准库发送一个 Ping TLV 帧：

```bash
python3 - <<'PY'
import socket

s = socket.create_connection(("127.0.0.1", 9417), timeout=2)
s.settimeout(2)
s.sendall(bytes.fromhex("00 00 00 03 01 00 00"))  # length=3，Ping TLV
print("recv hex:", s.recv(64).hex(" "))
s.close()
PY
```

预期：

```text
recv hex: 00 00 00 03 02 00 00
```

自动验收：

```bash
# 纯解析测试：线格式、任意切点半包、粘包、边界与非法输入（14 个断言）
./build/bin/day17_protocol_test

# 端到端验收：脚本自己拉起 day17_framing_server，共 19 个检查
python3 scripts/day17_framing_check.py
```

预期分别输出：

```text
[RESULT] PASS (14 checks)
[RESULT] PASS (19 checks)
```

`day17_framing_check.py` 覆盖：Ping/Pong、一次发送多个帧、8 个半包切点、二进制 Value、65536 字节 payload 边界、7 种非法输入被关闭、心跳保持与静默超时。脚本默认使用 `./build/bin/day17_framing_server`，并占用端口 `9417`。

---

## 目录结构

```text
cpp-reactor-server/
├── CMakeLists.txt
├── README.md
├── docs/
│   ├── architecture.md          # 架构、协议与状态机设计
│   └── debug-log.md             # 真实 Bug 排查记录
├── include/
│   ├── base/
│   │   ├── Buffer.h
│   │   └── ThreadPool.h
│   └── net/
│       ├── Acceptor.h
│       ├── Channel.h
│       ├── EpollPoller.h
│       ├── EventLoop.h
│       ├── EventLoopThread.h
│       ├── EventLoopThreadPool.h
│       ├── TcpConnection.h
│       ├── TcpServer.h
│       ├── TimerQueue.h
│       └── Protocol.h           # Day 17：长度前缀帧 + TLV 编解码
├── src/
│   ├── base/                    # Buffer、ThreadPool 实现
│   └── net/                     # 网络模块与 Protocol 实现
├── examples/
│   ├── echo_blocking.cpp        # Day 1：阻塞 echo
│   ├── echo_epoll_lt.cpp        # Day 2–3：非阻塞 epoll LT echo
│   ├── echo_reactor.cpp         # Day 4–9：单线程 Reactor（历史协议）
│   ├── day14_echo_server.cpp    # 业务线程池版 echo
│   ├── day14_bench.cpp          # 一发一收压测客户端
│   ├── day15_timer_test.cpp     # TimerQueue 验收
│   ├── day16_heartbeat_server.cpp   # 历史：裸文本心跳服务端
│   ├── day16_heartbeat_client.cpp   # 历史：裸文本心跳客户端
│   ├── day17_protocol_test.cpp      # 纯解析自测
│   └── day17_framing_server.cpp     # Day 17 帧协议服务端
├── tests/
└── scripts/
    ├── day14_qps_matrix.sh
    ├── day15_timer_strace.sh
    ├── day16_heartbeat_check.sh
    ├── day17_framing_check.py
    ├── day18_load.py
    └── day18_rate_sweep.sh
```

---

## 架构设计

### 当前多线程 Reactor

```mermaid
flowchart TD
    M["Main EventLoopAcceptor：只负责 accept4"] -->|"runInLoop 投递新连接"| S1["Sub EventLoop 1EpollPoller + TimerQueue + eventfd"]
    M -->|"runInLoop 投递新连接"| S2["Sub EventLoop NEpollPoller + TimerQueue + eventfd"]
    S1 --> C1["TcpConnection（归属固定）inputBuffer_ / outputBuffer_"]
    S2 --> C2["TcpConnection（归属固定）inputBuffer_ / outputBuffer_"]
    C1 --> R["handleRead → TcpServer::onMessage"]
    R --> F["while decodeFrame长度前缀 + TLV 校验"]
    F -->|"Ping TLV"| P["io 线程直接回 Pong不进业务池"]
    F -->|"Data TLV：拷贝 Value"| B["业务线程池computeCallback_"]
    B -->|"runInLoop 回投"| W["编码响应帧TcpConnection::send → EPOLLOUT"]
    P --> W
```

当前实现的几条不变式：

- 主 loop 的 `Acceptor` 只负责接入；新连接按轮询分给某个 sub `EventLoop`，建立后归属固定，不迁移。
- 每个 sub `EventLoop` 有独立的 `epoll_wait`、`TimerQueue`、任务队列和 `eventfd` 唤醒。
- 连接对象只由所属 io 线程读写；跨线程不直接操作连接，统一用 `runInLoop / queueInLoop` 投递动作，再通过 `eventfd` 唤醒目标 loop。
- 业务线程池只接受值（如 `std::string`）和 `weak_ptr`；算完后通过 `runInLoop` 回投到连接所属 io 线程，才调用 `send()`。
- `TimerQueue` 用最小堆管理定时器，用 `timerfd` 把到期时间转成 epoll 事件；回调在所属 `EventLoop` 线程执行。
- 所有 fd 使用非阻塞 IO；发送不假设一次写完，由输出缓冲和 `EPOLLOUT` 处理。

### Day 17 数据流

```text
epoll_wait 返回可读
  → TcpConnection::handleRead：readFd 追加 inputBuffer_、刷新最后活跃时间
  → TcpServer::onMessage
      → while (decodeFrame)：完整帧才消费，半包保留等下一次可读
          → Ping TLV：io 线程直接编码 Pong 帧并 send
          → Data TLV：Value 拷贝后交给业务回调 / 线程池
              → computeCallback_ 返回响应
              → runInLoop 回投 io 线程
              → encodeFrame(Data TLV) → conn->send → 输出缓冲 / EPOLLOUT
          → 协议错误：protocolErrors_++ → 日志 → conn->shutdown() → 统一关闭路径
```

压测入口沿用同一条协议路径：`scripts/day18_load.py →（4 字节 length + Data TLV）→ day17_framing_server`；响应由客户端逐字节校验并与请求配对。Day 18 没有为压测增加旁路协议。

---

## 协议设计

### 帧格式：4 字节长度前缀 + TLV payload

```text
帧：
+----------------------------+----------------------------------------------+
| length：4 字节，网络字节序  | payload：length 字节，至少包含一个 TLV        |
+----------------------------+----------------------------------------------+

payload 内的 TLV：
+------------+------------------+----------------------+
| Type：1 B  | Len：2 B，网络序  | Value：Len 字节       |
+------------+------------------+----------------------+
```

- 帧头 `length` 是 `uint32_t` 大端，**只表示 payload 长度**，不包含自身 4 字节。
- `payload` 长度合法范围：`3 ≤ length ≤ 65536`；`payload` 必须由完整 TLV 刚好铺满，不允许半截 TLV 或尾部残余。
- TLV 的 `Len` 是 `uint16_t` 大端，**只表示 Value 长度**，不包含 Type 和 Len；单 TLV 的 Value 最大 65533 字节。
- Type 是本项目自定义编号：

| Type | 含义  | Len | Value |
| --- | --- | --- | --- |
| `0x01` | Ping 心跳请求 | 必须为 0 | 空   |
| `0x02` | Pong 心跳响应 | 必须为 0 | 空   |
| `0x10` | Data 业务数据 | 0 ～ 65533 | 业务字节，可含 `0x00`、`0x0A` |
| 其他  | 未定义 | 结构合法时忽略 | 前向兼容 |

一帧可以包含多个 TLV：每个 Ping 立即回一个 Pong，每个 Data 各自作为一条业务请求并得到一个 Data 响应；业务线程池并发处理时，多个 Data 的响应顺序不被保证。

这套 TLV 格式给设备接入 / 上报场景留了扩展位：以后新增设备状态、控制命令等字段时分配新的 Type 即可，旧接收端可以按 Len 跳过不认识的字段；目前只实现了 Ping、Pong、Data 三种。

十六进制示例：

```text
Ping  = 00 00 00 03 01 00 00
Pong  = 00 00 00 03 02 00 00
Data "hi" = 00 00 00 05 10 00 02 68 69
```

### 解码规则

- `decodeFrame(Buffer&)` 返回三种状态：`kFrame`（完整帧，消费 `4 + length` 字节）、`kNeedMore`（不完整，不消费）、`kProtocolError`（非法，不消费，由调用方关闭连接）。
- 先读 4 字节头并做 `ntohl`，立即检查长度范围；超限只凭 4 字节头就拒绝，不等待正文，也不按对端声明的长度分配内存。
- 合法但正文未到齐时返回 `kNeedMore`，字节原样留在 `Buffer`，等下一次 `EPOLLIN`，不在 io 线程阻塞等包。
- `onMessage` 用 `while` 连续拆帧：一次 `recv` 里的多帧全部处理；每个完整帧消费后继续下一帧。
- 解析 TLV 时检查 `Len <= 当前 payload 剩余字节数`；结构校验、已定义控制字段校验全部通过才消费并派发。
- 协议错误走 `conn->shutdown()` 的统一关闭路径，不抛异常、不裸 `close(fd)`。

### 心跳机制

- 客户端周期性发送 **Ping TLV**，服务端在 io 线程直接回复 **Pong TLV**，不经过业务线程池，慢业务不拖住心跳。
- 心跳是帧协议的一部分：Day 16 的裸文本 `ping\n` / `pong\n` 不再兼容。
- `TcpConnection` 用单调时钟 `steady_clock` 记录最后一次收到对端字节的时间 `lastActiveTime_`；每次 `handleRead` 读到字节就刷新。
- 每个 `EventLoop` 通过 `runEvery` 注册扫描器，只扫描本线程负责的连接表，不加锁；超时后复用 `shutdown → handleClose → remove/close/closeCallback` 正常关闭。
- 当前空闲超时按“是否收到对端字节”判断，属于**字节级**活性；它不等于 TCP keepalive，也不能单独防御 slowloris 慢速发送。

---

## 已有验收与压测记录

### Day 18：最终压测（Day 17 帧协议版本）

> 测试日期：2027-01-01　｜　被测代码commit：c033c58
>
> 结论只适用于下列环境，**不是 ARM 开发板或公网数据**。

**环境**：WSL2（Ubuntu 24.04.4 LTS）、AMD Ryzen 7 7435H、`nproc=4`（WSL 可见逻辑核）、g++ 13.3.0、Python 3.12.3。

**被测**：`day17_framing_server`，`REACTOR_SAN=none`（`-O2`，无 sanitizer），
`ioThreads=2`、`bizThreads=2`、`heartbeatSec=0`（关闭空闲扫描），
Data Value=64B，业务为原样回显（无人工 sleep）。

**负载**：`scripts/day18_load.py`，开环定速，32 条已建连 TCP，预热 2s 不计，
正式测 10s，单请求超时 2000ms。QPS=校验成功的完成数 ÷ 墙钟；延迟从**预定发出时刻**到收齐完整响应帧，另外记录 `send-lag`。

| 组   | io 线程 | 业务线程 | 连接数 | 目标速率(req/s) | 完成 QPS | p50(ms) | p99(ms) | send-lag p99(ms) | 超时/错配 | 结论  |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| A 轻载 | 2   | 2   | 32  | 500 | 500 | 1.32 | 1.99 | 1.35 | 0 / 0 | 未到顶 |
| B 稳定点 | 2   | 2   | 32  | 2000 | 2000 | 0.70 | 2.05 | 1.25 | 0 / 0 | 三轮低延迟可复现，最终报这个保守点 |
| C 高排队 / 过载证据 | 2   | 2   | 32  | 32000 | 31738 | 94.74 | 257.01 | 62.65 | 0 / 0 | 延迟已失控，仅作拐点 / 过载证据，不是容量 |

**怎么读这张表**：

- A 组是轻载基线，`ratio=100%`、零错误、p99 约 2ms，说明生成器跟得上、协议配对正确。
- B 组取 `rate=2000` 的三次独立观测（首轮扫频、io=2 对照、biz=2 对照）的中位数：三轮均零错误、完成 QPS 都到 2000、p99 为 2.05 / 2.05 / 2.15ms。这里把“稳定点”定义为**低延迟能复现**，不是只要零超时就叫稳定。
- C 组的 QPS 仍接近目标、零超时，但 `inflight_avg=3350.59`、p99 比轻载高两个数量级：这是**高排队、延迟饱和**的证据，不能写成“服务器最大 QPS=31738”。把目标继续加到 16000 / 24000 / 32000 时，p99 依次约为 31.78 / 74.22 / 257.01ms，`inflight_avg` 依次为 173.38 / 559.30 / 3350.59，说明排队在持续累积。
- 4000 档早期两次单次结果为 p99 1.81～1.98ms；但之后同一配置在长驻服务端上连续重复三轮，QPS 3983、零错误，p99 却是 12.02 / 12.12 / 9.72ms，`inflight_avg` 也升到 8.72～19.21。两组差异大且来源未完全定位，因此**没有把 4000 列为稳定代表点，也没有挑其中最好的一次当结论**。
- 过载区本身的抖动也很大：另一次 `rate=32000` 原版测得 p99 476.78ms，表中 257.01ms 只是其中一轮的代表值，不是稳定上限。

**瓶颈归因（单变量对照 + CPU 证据）**：

- **连接数**：同目标 rate=4000，连接数 32 → 64，QPS 都 4000，p99 1.81 → 1.80ms，基本不变；这个区间增加连接没有收益，连接数不是当前瓶颈。
- **io 线程**：同 rate=2000，io=1 / 2 / 4 都完成 2000 QPS，p99 分别为 2.16 / 2.05 / 4.38ms，没有单调变好；io=4 的尾延迟反而更高。该档已能跑满目标，不能用完成 QPS 判断 io 线程上限。
- **业务线程**：同 rate=2000，biz=0 / 2 / 6 的 QPS 为 1991 / 2000 / 1992，p99 为 5.17 / 2.15 / 16.50ms。业务内联在 io 线程（biz=0）时尾延迟更差，本轮 biz=2 最好；这些都是单次观测，p99 尾部有波动，不能据此宣称线程越多越好或越少越好。
- **CPU**：对 `rate=8000` 在正式测量中后段重复采样，Python 单进程压测客户端持续占用约 80%～100% 的**一个逻辑核**；服务端两个 sub EventLoop 各约 20%～30%，两个业务线程各约 10%～20%，主线程约 0%，整机仍有一定空闲。因此至少在这一档，**单进程 Python 生成器已是主要限制，不能把完成数当作服务器物理极限**。更高档位没有再做 CPU 采样，不进一步强行归因。

**复现**：

```bash
cmake -S . -B build-none -DREACTOR_SAN=none
cmake --build build-none -j"$(nproc)"

# 终端 A：每轮单独启动；runSeconds 覆盖预热 + 测量 + 超时余量
./build-none/bin/day17_framing_server 9417 2 0 30 2 | tee /tmp/day18_server.log

# 终端 B：B 组复现；A 组把 2000 改成 500，C 组改成 32000
python3 scripts/day18_load.py --port 9417 --conns 32 --rate 2000 \
  --duration 10 --warmup 2 --payload 64 --timeout-ms 2000 | tee /tmp/day18_b.log
```

**边界**：x86_64 WSL2 本机环回、明文、已建连稳态、单台 Python 生成器；不是 ARM、不是真实设备总线，也不是公网 RTT / 带宽 / TLS 数据。未注入人工业务耗时，不能把 Day 14 的 5ms 模拟业务数字当作本表成绩。ASan 构建只用于功能和内存正确性（同 rate=2000 时 ASan 组 p99 为 16.72ms，`build-none` 为 2.12ms），不进性能表。历史 Day 12 / Day 14 结果见下文对应标题。

### Day 17：分帧层验收

- `day17_protocol_test`：14 个断言，覆盖线格式、三帧粘包、每一个字节切点的半包、65536 上限、零长度 / 超上限 / TLV 越界 / 非空控制字段等。
- `scripts/day17_framing_check.py`：19 个端到端检查，覆盖 Ping/Pong、一次发 3 帧、8 个半包切点、二进制 Value、65536 边界、7 种非法输入关闭、心跳保持、静默超时、服务端不崩溃。
- 参考实现的期望统计：`frames=24 errors=7`、`pings=11 idleClosed=1`；若修改测试用例，需同步重算期望值。

### Day 12：多线程 Reactor 验收（历史阶段）

- 6 连接 × 50 轮 × 1400B 并发 echo：`ok=50 mismatch=0`（6/6 通过）
- 3 个 IO 线程轮询分配：连接数 2/2/2
- 每条连接 `fd → epfd → tid` 全程不变（归属固定，不迁移）
- Day 12 当时遗留的新连接注册延迟 ≤1000ms 问题，已在 Day 13 用 `eventfd` + `runInLoop` 消除

### Day 14：线程池对照压测（历史阶段）

> 这些数字是 Day 14 的 **未分帧 echo + 5ms 模拟业务耗时** 结果，不是 Day 17 帧协议版本的性能成绩；分帧后的最终压测见上文 Day 18。环境是 x86_64 WSL2 本机环回，也不能当作 ARM 开发板或真实嵌入式设备的性能数据。

环境：WSL2 Ubuntu、8 核、`-O2`（`REACTOR_SAN=none`）、本机环回、客户端与服务端同机  
（**客户端可能先到顶，数字只代表这套组合**）。

业务：echo + 5ms 模拟耗时（`sleep` 型，等待型业务）。

| 组   | io  | biz | 并发  | QPS | p50 | p99 | 判定  |
| --- | --- | --- | --- | --- | --- | --- | --- |
| A   | 2   | 0   | 8   | 356 | 16.97ms | 34.47ms | PASS |
| B   | 2   | 6   | 8   | 1090 | 5.85ms | 11.15ms | PASS |
| C   | 4   | 0   | 8   | 721 | 11.12ms | 11.60ms | PASS |
| D   | 4   | 6   | 8   | 1085 | 5.84ms | 11.11ms | PASS |

复现：

```bash
cmake -S . -B build-none -DREACTOR_SAN=none && cmake --build build-none -j4
./scripts/day14_qps_matrix.sh 8 300 64 5000
```

当时得到的结论：业务耗时 5ms 时，吞吐上限 ≈ `池线程数 / 5ms`；把业务留在 io 线程里，上限 ≈ `io线程数 / 5ms`，且会拖慢同 loop 的所有连接。该结论对应“等待型业务”模型，不代表 CPU 密集业务。

---

## 调试记录

详见 [`docs/debug-log.md`](docs/debug-log.md)，重点记录能复现、能定位、能验证的真实问题：

- Day 17：删掉 TLV 内层 Len 边界检查，ASan 报 `heap-buffer-overflow`
- Day 16：心跳扫描时边遍历连接表边 `shutdown`，close 回调 erase 当前节点，ASan 报 `heap-use-after-free`
- Day 15：`timerfd` 到期后未及时读取 / 重装，`epoll_wait` 立即返回，CPU 接近 100%
- 其他阶段的 GDB backtrace、ASan / UBSan、TSan 与 strace 排查

---

## 学习笔记 / 博客

[点击进入博客](https://www.cnblogs.com/abnb250/articles/23526793)

---

## 下一步

Day 1–18 已完成，项目一进入收尾维护。最终压测见上文「Day 18：最终压测（Day 17 帧协议版本）」；当前只实现 x86_64 WSL2 用户态版本，未做 ARM 交叉编译与开发板实测。

### 面向嵌入式方向的后续可选扩展（尚未开始）

- [ ] 把 TLV 扩展为设备接入 / 上报 / 控制协议：定义状态上报、参数设置等 Type 及对应单元测试
- [ ] 若时间允许：交叉编译到 ARM Linux 开发板，跑通协议测试并记录内存、CPU 与延迟，和 WSL2 结果分开报告
- [ ] 补齐目标岗位要求但本项目未覆盖的知识：UART / I2C / SPI / CAN、设备树、RTOS 或内核驱动基础（不写进本项目的已完成项）

---

## 参考资源

- 《Linux 高性能服务器编程》—— 游双
- 《Effective C++》—— Scott Meyers
- 《计算机网络：自顶向下方法》
- 《深入理解计算机系统》（CSAPP）
- muduo 网络库源码（仅参考设计，不照抄）
- 小林 coding 图解网络
- 《UNIX 环境高级编程》（APUE）
- 《Linux / UNIX 系统编程手册》
- 代码随想录

---

## 贡献

本项目为个人学习项目，欢迎提出 Issue 和 Pull Request。

---

## License

MIT License