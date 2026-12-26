#!/usr/bin/env bash
# =============================================================================
# day16_heartbeat_check.sh：心跳验收一条龙。
# 用法：./scripts/day16_heartbeat_check.sh [port] [runSeconds]
#   默认 port=9416, runSeconds=8。
# 验收：
#   1) 正常客户端每 300ms 发 ping，20 次全部收到 pong；
#   2) 静默客户端 2s 超时后被服务端关闭；
#   3) 服务端统计 idleClosed=1，且日志里有 idle timeout。
# 建议在非 ASan 构建上跑，日志更干净。
# =============================================================================
set -euo pipefail

BIN_DIR="${BIN_DIR:-./build/bin}"
PORT="${1:-9416}"
RUN_SECONDS="${2:-8}"
SERVER="$BIN_DIR/day16_heartbeat_server"
CLIENT="$BIN_DIR/day16_heartbeat_client"

for f in "$SERVER" "$CLIENT"; do
    if [[ ! -x "$f" ]]; then
        echo "missing binary: $f (先 cmake --build build -j4)" >&2
        exit 1
    fi
done

LOG_DIR="${TMPDIR:-/tmp}/day16_heartbeat"
mkdir -p "$LOG_DIR"
SERVER_LOG="$LOG_DIR/server.log"
PING_LOG="$LOG_DIR/ping.log"
SILENT_LOG="$LOG_DIR/silent.log"
rm -f "$SERVER_LOG" "$PING_LOG" "$SILENT_LOG"

"$SERVER" "$PORT" 2 2.0 "$RUN_SECONDS" >"$SERVER_LOG" 2>&1 &
server_pid=$!
sleep 0.4

"$CLIENT" 127.0.0.1 "$PORT" 300 20 >"$PING_LOG" 2>&1 &
ping_pid=$!
"$CLIENT" 127.0.0.1 "$PORT" 0 0 >"$SILENT_LOG" 2>&1 &
silent_pid=$!

set +e
wait "$silent_pid"; silent_rc=$?
wait "$ping_pid"; ping_rc=$?
wait "$server_pid"; server_rc=$?
set -e

fail=0
[[ $silent_rc -eq 0 ]] || { echo "silent client rc=$silent_rc"; fail=1; }
[[ $ping_rc -eq 0 ]] || { echo "ping client rc=$ping_rc"; fail=1; }
[[ $server_rc -eq 0 ]] || { echo "server rc=$server_rc"; fail=1; }

grep -q '\[client\] done: pings=20 pongs=20' "$PING_LOG" || {
    echo "ping client did not finish 20 pings"; fail=1; }
grep -q '\[client\] server closed after' "$SILENT_LOG" || {
    echo "silent client was not closed by server"; fail=1; }
grep -q '\[heartbeat\] idle timeout' "$SERVER_LOG" || {
    echo "server did not log idle timeout"; fail=1; }
grep -q 'idleClosed=1' "$SERVER_LOG" || {
    echo "server idleClosed != 1"; fail=1; }

echo "--- server heartbeat lines ---"
grep -E '\[heartbeat\]|\[conn\] fd=.*offline' "$SERVER_LOG" || true
echo "--- ping client tail ---"
tail -2 "$PING_LOG"
echo "--- silent client tail ---"
tail -2 "$SILENT_LOG"

if [[ $fail -eq 0 ]]; then
    echo "[RESULT] PASS"
else
    echo "[RESULT] FAIL"
fi
exit $fail
