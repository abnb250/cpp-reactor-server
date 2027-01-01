#!/usr/bin/env bash
# ---- 【P2-2】day18_rate_sweep.sh：按“只改一个旋钮”的纪律跑一组定速扫频 ----
# 用法：./scripts/day18_rate_sweep.sh [rate ...]
#   默认 rate=250 500 1000 2000 4000 8000；不传参就跑默认组。
#   环境变量可覆盖：SERVER_BIN / IO_THREADS / BIZ_THREADS / CONNS / PAYLOAD /
#                   DURATION / WARMUP / PORT / OUT_DIR / TIMEOUT_MS。
# 注意：BIZ_THREADS 要生效，day17_framing_server.cpp 必须已经加上第 5 个可选参数。
set -euo pipefail

SERVER_BIN="${SERVER_BIN:-./build-none/bin/day17_framing_server}"
LOAD_PY="${LOAD_PY:-scripts/day18_load.py}"
PORT="${PORT:-9417}"
IO_THREADS="${IO_THREADS:-2}"
BIZ_THREADS="${BIZ_THREADS:-2}"
CONNS="${CONNS:-32}"
PAYLOAD="${PAYLOAD:-64}"
DURATION="${DURATION:-10}"
WARMUP="${WARMUP:-2}"
OUT_DIR="${OUT_DIR:-/tmp/day18_sweep}"
# 给服务端留足 warmup + 正式测量 + 超时等待 + 启动余量；stop() 才会打印 stats。
SERVER_RUN_SECONDS="${SERVER_RUN_SECONDS:-$(awk -v w="$WARMUP" -v d="$DURATION" 'BEGIN { printf "%d", w + d + 8 }')}"

if [[ "$SERVER_BIN" != *build-none* ]]; then
  echo "[sweep] WARN: SERVER_BIN=$SERVER_BIN 不是 build-none；只能做反例，不能写进成绩表" >&2
fi
if [[ "$#" -gt 0 ]]; then
  RATES=("$@")
else
  RATES=(250 500 1000 2000 4000 8000)
fi

mkdir -p "$OUT_DIR"
spid=""
cleanup() {
  if [[ -n "$spid" ]] && kill -0 "$spid" 2>/dev/null; then
    kill "$spid" 2>/dev/null || true
    wait "$spid" 2>/dev/null || true
  fi
}
trap cleanup EXIT INT TERM

rc_all=0
for rate in "${RATES[@]}"; do
  srv_log="$OUT_DIR/server_${rate}.log"
  cli_log="$OUT_DIR/client_${rate}.log"
  echo "=== rate=$rate conns=$CONNS io=$IO_THREADS biz=$BIZ_THREADS payload=$PAYLOAD ==="

  # heartbeatSec=0：关闭空闲扫描，避免把“压测客户端停顿”误判为服务端踢人。
  "$SERVER_BIN" "$PORT" "$IO_THREADS" 0 "$SERVER_RUN_SECONDS" "$BIZ_THREADS" >"$srv_log" 2>&1 &
  spid=$!
  sleep 0.3
  if ! kill -0 "$spid" 2>/dev/null; then
    echo "[sweep] server died, see $srv_log" >&2
    cat "$srv_log" >&2
    exit 1
  fi

  set +e
  python3 "$LOAD_PY" --port "$PORT" --conns "$CONNS" --rate "$rate" \
    --duration "$DURATION" --warmup "$WARMUP" --payload "$PAYLOAD" \
    --timeout-ms "${TIMEOUT_MS:-2000}" 2>&1 | tee "$cli_log"
  rc=${PIPESTATUS[0]}
  set -e
·
  wait "$spid" || true
  spid=""
  grep -E '\[protocol\] stats|\[heartbeat\] stats' "$srv_log" | tail -n 2 || true
  if [[ "$rc" -ne 0 ]]; then
    rc_all=1
    echo "[sweep] rate=$rate 不是 PASS：超载点也是数据，但不能写成“稳定容量”" >&2
  fi
done
exit "$rc_all"
