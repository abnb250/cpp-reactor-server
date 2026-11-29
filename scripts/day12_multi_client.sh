#!/usr/bin/env bash
# =============================================================================
# day12_multi_client.sh：N 条连接并发 echo，自己判对错。
#
# 用法：./scripts/day12_multi_client.sh [port] [clients] [rounds]
#   默认：8888 端口、6 条连接、每连接 50 轮、每轮 1400 字节 payload。
#
# 判定：任何一条客户端退出码非 0（mismatch / sendFailed / 超时）→ 整体失败。
# =============================================================================
set -u

PORT=${1:-8888}
CLIENTS=${2:-6}
ROUNDS=${3:-50}
OUT=/tmp/day12_clients
mkdir -p "$OUT"

pids=()
for i in $(seq 0 $((CLIENTS - 1))); do
    ./build/bin/day9_echo_client "$PORT" "$i" "$ROUNDS" 1400 0 \
        > "$OUT/client_$i.log" 2>&1 &
    pids+=($!)
done

fail=0
for i in "${!pids[@]}"; do
    if wait "${pids[$i]}"; then
        :
    else
        echo "[FAIL] client $i exit=$?"
        fail=1
    fi
    cat "$OUT/client_$i.log"
done

if [ "$fail" -ne 0 ]; then
    echo "[RESULT] FAIL"
    exit 1
fi

echo "[RESULT] PASS: $CLIENTS clients x $ROUNDS rounds, no mismatch"
