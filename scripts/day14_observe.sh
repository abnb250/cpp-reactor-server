#!/usr/bin/env bash
# =============================================================================
# day14_observe.sh：压测时在另一个终端盯着服务端，把"线程模型"变成可见的数字。
#
# 用法：./scripts/day14_observe.sh <pid> <port> [samples] [intervalMs]
#   例：./scripts/day14_observe.sh 12345 9300 5 1000
#
# 看四样东西：
#   threads —— 是不是 1 main + io + biz（少一根就是池没起来 / 数错了）
#   fds     —— 每 loop 一个 epfd + 一个 eventfd + listenfd + 每条连接一个
#   established —— 当前并发连接数（和客户端 conns 对得上吗）
#   每线程 CPU —— io 线程应该"很闲"（只搬运），池线程在睡眠型业务下也不高
#
# 【设计意图】不依赖 perf / pidstat，只读 /proc 和 ss：WSL2 里不一定装了那些工具。
# =============================================================================
set -u

PID=${1:?usage: day14_observe.sh <pid> <port> [samples] [intervalMs]}
PORT=${2:?missing port}
SAMPLES=${3:-5}
INTERVAL_MS=${4:-1000}

[ -d "/proc/$PID" ] || { echo "[FAIL] /proc/$PID 不存在（进程退了？）"; exit 2; }

interval_s=$(awk -v ms="$INTERVAL_MS" 'BEGIN{printf "%.3f", ms/1000}')

est_conns() {
    # 只数 ESTABLISHED 的连接：按本地端口过滤，去掉 ss 的表头
    ss -tn state established "( sport = :$PORT )" 2>/dev/null | tail -n +2 | wc -l
}

for i in $(seq 1 "$SAMPLES"); do
    echo "================ sample $i / $SAMPLES ================"
    printf 'threads=%-3s fds=%-4s rss=%-8s established=%-4s\n' \
        "$(ls /proc/$PID/task 2>/dev/null | wc -l)" \
        "$(ls /proc/$PID/fd   2>/dev/null | wc -l)" \
        "$(awk '/VmRSS/{print $2" " $3}' /proc/$PID/status 2>/dev/null)" \
        "$(est_conns)"

    echo '---- 每线程 CPU（%CPU 是生命周期平均，看相对大小；TIME 是累计 CPU 时间）----'
    ps -L -o tid,pcpu,time,stat,comm -p "$PID" 2>/dev/null | head -24

    if [ "$i" -lt "$SAMPLES" ]; then sleep "$interval_s"; fi
done

cat <<'TIP'

---- 补充判据（手动跑一次，成本很低）----
1) fd 上限：        grep 'open files' /proc/<pid>/limits
2) accept 是否丢：  nstat -az TcpExtListenOverflows TcpExtListenDrops
                    （两个数在涨 = accept 跟不上，base loop 单点的硬证据）
3) backlog 水位：   ss -ltn 'sport = :<port>'      （Recv-Q > 0 且在涨 = 排队的连接）
4) TIME_WAIT 数量： ss -s | grep -i timewait
5) 系统调用占比：   strace -c -f -p <pid>          （只跟 3 秒，看 epoll_wait/read/write 的占比）
TIP
