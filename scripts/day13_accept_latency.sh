#!/usr/bin/env bash
# =============================================================================
# day13_accept_latency.sh：量 "accept4 返回 → 该 connfd 被 EPOLL_CTL_ADD 注册" 的时间差。
#
# 用法：./scripts/day13_accept_latency.sh [port] [io_threads]
#   BIN 可用环境变量覆盖，默认 ./build/bin/day12_echo_server
#
# 判据：Day 12 是 ~1000ms（等 poll 超时）；Day 13 应落在 1~3ms。
#   这个 1~3ms 含 strace（ptrace）放大，原生真实值在几十微秒量级，
#   真值请看不带 strace 的 day13_wakeup_test。
# =============================================================================
set -u

PORT=${1:-8888}
IOTHREADS=${2:-2}
BIN=${BIN:-./build/bin/day12_echo_server}
ST=/tmp/day13_accept.strace
LOG=/tmp/day13_accept_server.log

# ---- 前置检查：二进制 / 工具 / 端口 ----
[ -x "$BIN" ] || { echo "[FAIL] 找不到可执行文件：$BIN（先编译）"; exit 2; }
command -v strace >/dev/null || { echo "[FAIL] 没装 strace"; exit 2; }
command -v nc     >/dev/null || { echo "[FAIL] 没装 nc（netcat-openbsd）"; exit 2; }
if ss -ltn 2>/dev/null | grep -qE ":$PORT\b"; then
    echo "[FAIL] 端口 $PORT 已被占用（大概率是上次没退干净的 day12_echo_server）："
    ss -ltnp 2>/dev/null | grep -E ":$PORT\b"
    echo "       先 kill 掉它，或换端口：$0 8899 $IOTHREADS"
    exit 2
fi

rm -f "$ST" "$LOG"
strace -f -ttt -e trace=accept4,epoll_ctl -o "$ST" \
       "$BIN" "$PORT" "$IOTHREADS" >"$LOG" 2>&1 &
spid=$!

# ---- 等服务端真正 listen（以日志为准，最多 3 秒），并确认它没提前挂 ----
for _ in $(seq 1 60); do
    grep -q 'listening' "$LOG" 2>/dev/null && break
    kill -0 "$spid" 2>/dev/null || break
    sleep 0.05
done
if ! kill -0 "$spid" 2>/dev/null; then
    echo "[FAIL] 服务端没能起来，日志如下："
    sed 's/^/    /' "$LOG"
    exit 2
fi

# ---- 连一次 ----
printf 'ping\n' | timeout 3 nc -q 1 127.0.0.1 "$PORT" >/dev/null 2>&1 \
    || echo "[WARN] nc 返回非 0，连接可能没建立"
sleep 0.3

# ---- 收尾：杀被追踪的服务端，让 strace 自己退；绝不留孤儿占端口 ----
srv=$(pgrep -P "$spid" | head -1)      # strace 的直接子进程 = 服务端
kill "$srv" 2>/dev/null

for _ in $(seq 1 50); do               # 最多等 1 秒，别无条件 wait
    kill -0 "$spid" 2>/dev/null || break
    sleep 0.02
done

kill -9 "$spid" 2>/dev/null            # 兜底：strace 还不走就强杀
wait "$spid" 2>/dev/null || true
pkill -f "day12_echo_server $PORT" 2>/dev/null || true   # 保险：清掉任何残留

# ---- 第一条 accept4 之后的第一条 EPOLL_CTL_ADD，就是这条连接的注册 ----
out=$(awk '
    /accept4\(/ && t1=="" { t1=$2; a=$1 }
    /EPOLL_CTL_ADD/ && t1!="" {
        printf "accept4  tid=%s t=%.6f\n", a, t1;
        printf "EPOLL_ADD tid=%s t=%.6f\n", $1, $2;
        printf "GAP = %.3f ms\n", ($2-t1)*1000;
        exit
    }
' "$ST")

if [ -z "$out" ]; then
    echo "[FAIL] trace 里没有 accept4：连接根本没进到被追踪的进程。"
    echo "       trace 里最后的 epoll_ctl："
    grep 'epoll_ctl' "$ST" 2>/dev/null | tail -5 | sed 's/^/    /'
    echo "       服务端日志："
    tail -5 "$LOG" 2>/dev/null | sed 's/^/    /'
    exit 1
fi
echo "$out"