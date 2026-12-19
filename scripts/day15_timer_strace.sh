#!/usr/bin/env bash
# =============================================================================
# day15_timer_strace.sh：看 timerfd 如何把"时间"变成事件。
# 用法：./scripts/day15_timer_strace.sh [bin] [out]
#   默认 bin=./build/bin/day15_timer_test, out=/tmp/day15_timer.strace
# 看三件事：
#   1) timerfd_create 出现几次 —— base + 每个 sub loop 各一次（预期 3）
#   2) timerfd_settime 出现多次 —— 每次堆顶变化都要重新武装
#   3) read 出现在 timerfd 到期后 —— 不读 = LT 一直就绪 = CPU 空转
# =============================================================================
set -euo pipefail
BIN="${1:-./build/bin/day15_timer_test}"
OUT="${2:-/tmp/day15_timer.strace}"
if [[ ! -x "$BIN" ]]; then
    echo "binary not found: $BIN" >&2
    exit 1
fi
ASAN_OPTIONS=detect_leaks=0 strace -f -tt -e trace=timerfd_create,timerfd_settime,read,epoll_wait \
       -o "$OUT" "$BIN"
echo "trace written to $OUT"
echo "timerfd_create count: $(grep -c 'timerfd_create' "$OUT" || true)"
echo "timerfd_settime count: $(grep -c 'timerfd_settime' "$OUT" || true)"
echo "--- first 20 timerfd / read lines ---"
grep -E 'timerfd_create|timerfd_settime|timerfd' "$OUT" | head -20 || true
