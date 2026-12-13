#!/usr/bin/env bash
# =============================================================================
# day14_qps_matrix.sh：同一份业务、不同线程配置下的 QPS / p99 对照实验。
#
# 用法：./scripts/day14_qps_matrix.sh [conns] [rounds] [payload] [bizDelayUs]
#   默认：8 连接 × 300 轮 × 64B，业务耗时 5000us（睡眠型：模拟查库 / 下游 RPC）。
#
# 环境变量：
#   BIN_DIR    默认按 build-none → build 找。QPS 必须在 -O2 构建上测（ASan 会砍掉一半以上）。
#   BASE_PORT  起始端口，默认 9300；每组用不同端口，避免 TIME_WAIT 打架。
#
# 四组对照：
#   A  io=2 biz=0   业务留在 io 线程（Day 13 行为）      ← 对照组
#   B  io=2 biz=6   业务进池
#   C  io=4 biz=0
#   D  io=4 biz=6
# 判据：B 的 QPS 应显著高于 A（本例约 2~4 倍），A 的 p99 应显著高于 B。
# =============================================================================
set -u

CONNS=${1:-8}
ROUNDS=${2:-300}
PAYLOAD=${3:-64}
DELAY_US=${4:-5000}
BASE_PORT=${BASE_PORT:-9300}

BIN_DIR=${BIN_DIR:-}
if [ -z "$BIN_DIR" ]; then
    if [ -x ./build-none/bin/day14_echo_server ]; then
        BIN_DIR=./build-none/bin
    elif [ -x ./build/bin/day14_echo_server ]; then
        BIN_DIR=./build/bin
        echo "[matrix] WARN: 用的是 ASan 构建，QPS 会明显偏低（只适合验证流程）"
    else
        echo "[FAIL] 找不到 day14_echo_server：先编译"
        echo "       cmake -S . -B build-none -DREACTOR_SAN=none && cmake --build build-none -j4"
        exit 2
    fi
fi

SRV=$BIN_DIR/day14_echo_server
CLI=$BIN_DIR/day14_bench
[ -x "$SRV" ] && [ -x "$CLI" ] || { echo "[FAIL] $BIN_DIR 里缺少可执行文件"; exit 2; }

echo "[matrix] conns=$CONNS rounds=$ROUNDS payload=$PAYLOAD bizDelay=${DELAY_US}us"
echo "[matrix] bin=$BIN_DIR  nproc=$(nproc 2>/dev/null || echo '?')"
echo
printf '| 组 | io | biz | 并发 | QPS | p50 | p99 | 判定 |\n'
printf '| --- | --- | --- | --- | --- | --- | --- | --- |\n'

run_one(){
    local tag=$1 io=$2 biz=$3
    local port=$NEXT_PORT
    NEXT_PORT=$((NEXT_PORT + 1))
    local slog=/tmp/day14_srv_${tag}.log
    local blog=/tmp/day14_bench_${tag}.log

    "$SRV" "$port" "$io" "$biz" "$DELAY_US" 0 >"$slog" 2>&1 &
    local spid=$!

    # 等服务端 listen（最多 4 秒）；起不来就别浪费一轮压测。
    local up=0
    for _ in $(seq 1 200); do
        grep -q 'listening' "$slog" 2>/dev/null && { up=1; break; }
        kill -0 "$spid" 2>/dev/null || break
        sleep 0.02
    done
    if [ "$up" -ne 1 ]; then
        printf '| %s | %s | %s | %s | - | - | - | 起不来 |\n' "$tag" "$io" "$biz" "$CONNS"
        tail -5 "$slog" | sed 's/^/    /'
        kill "$spid" 2>/dev/null; wait "$spid" 2>/dev/null
        return 1
    fi

    "$CLI" "$port" "$CONNS" "$ROUNDS" "$PAYLOAD" 5000 >"$blog" 2>&1
    local rc=$?

    # 收尾：杀服务端；留下服务端日志，供后面看 biz stats。
    kill -TERM "$spid" 2>/dev/null
    wait "$spid" 2>/dev/null

    local qps p50 p99 verdict wall_line
    wall_line=$(grep -m1 'wall=' "$blog" || true)
    qps=$(printf '%s\n' "$wall_line" | grep -o 'qps=[0-9]*'    | cut -d= -f2)
    p50=$(printf '%s\n' "$wall_line" | grep -o 'p50=[0-9.]*ms' | cut -d= -f2)
    p99=$(printf '%s\n' "$wall_line" | grep -o 'p99=[0-9.]*ms' | cut -d= -f2)
    [ -n "$p50" ] || printf '    [WARN] 解析不到 p50，原始行：%s\n' "${wall_line:-（无 wall 行）}" >&2
    if [ "$rc" -eq 0 ]; then verdict=PASS; else verdict=FAIL; fi

    if [ -z "$qps" ]; then
        printf '| %s | %s | %s | %s | - | - | - | %s(no output) |\n' \
               "$tag" "$io" "$biz" "$CONNS" "$verdict"
        tail -5 "$blog" | sed 's/^/    /'
        return 1
    fi

    printf '| %s | %s | %s | %s | %s | %s | %s | %s |\n' \
           "$tag" "$io" "$biz" "$CONNS" "$qps" "$p50" "$p99" "$verdict"

    [ "$rc" -eq 0 ] && return 0 || return 1
}

fail=0
NEXT_PORT=$BASE_PORT            # 每组用不同端口，避免 TIME_WAIT 影响下一组
run_one A 2 0 || fail=1
run_one B 2 6 || fail=1
run_one C 4 0 || fail=1
run_one D 4 6 || fail=1

echo
echo "[matrix] A → B 的 QPS 倍数就是'业务搬家'的收益，把这两个数抄进 README。"
echo "[matrix] 想验证'池是瓶颈'：conns 加到 32 再跑 B，QPS 应该顶在 池线程数/业务耗时 附近。"
[ "$fail" -eq 0 ] || { echo "[matrix] 有组失败，先看 /tmp/day14_*.log"; exit 1; }
