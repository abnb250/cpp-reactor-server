#!/usr/bin/env python3
# ---- 【P2-1】块 A：脚本头。压测器是测量工具，不是被测服务的一部分，读会即可 ----
# =============================================================================
# day18_load.py：面向 Day 17 帧协议（4B 长度前缀 + TLV）的定速开环压测器。
#
# 用法：
#   python3 scripts/day18_load.py --port 9417 --conns 32 --rate 2000 \
#       --duration 10 --warmup 2 --payload 64 --timeout-ms 2000
#
# 口径：
#   - 开环：调度表在开始前就定了，是否收到上一包都不影响下一包的预定时刻；
#   - 定速：第 i 个请求预定在 start + i / rate 秒发出，允许一连接多包在飞；
#   - 延迟：从“预定发出时刻”到“收齐对应响应帧”的墙钟时间（不是排序后挑大的）；
#   - 配对：Data Value 前 8 字节是本请求的全局序号，回显必须逐字节等于请求；
#   - QPS ：测量窗口内校验成功的请求数 /（最后一次收包 - 测量起点）。
#   - 只依赖 Python 3 标准库；只为方便使用，不是被测系统的一部分。
# =============================================================================
import argparse
import asyncio
import socket
import sys
import time

kTypeData = 0x10
kMaxValue = 65533


def make_value(seq: int, size: int) -> bytes:
    """Value = 8B 大端序号 + 填充；序号让同一连接上的乱序响应也能一一配对。"""
    return seq.to_bytes(8, "big") + bytes([seq & 0xFF]) * (size - 8)


def encode_data(value: bytes) -> bytes:
    """4B 大端 payload 长度 + TLV(Data, Len, Value)；Len 只数 Value。"""
    payload = bytes([kTypeData]) + len(value).to_bytes(2, "big") + value
    return len(payload).to_bytes(4, "big") + payload


def percentile(sorted_ns, p: float) -> float:
    """输入已排序；取 (n-1)*p 位置，返回毫秒。空样本返回 0。"""
    if not sorted_ns:
        return 0.0
    return sorted_ns[int((len(sorted_ns) - 1) * p)] / 1e6


async def run(args) -> int:
    period_ns = 1e9 / args.rate
    warm_count = int(round(args.rate * args.warmup))
    measured_count = int(round(args.rate * args.duration))
    total = warm_count + measured_count
    if warm_count < 0 or measured_count <= 0 or args.payload < 8:
        print("[load] bad arguments", file=sys.stderr)
        return 2

    # 每个序号一个槽：due/actual/finish 都是 monotonic_ns。
    due = [0] * total
    actual = [0] * total
    finish = [0] * total
    lat_due = [0] * total
    lat_actual = [0] * total
    done = bytearray(total)
    valid = bytearray(total)
    state = {"done": 0, "ok": 0, "mismatch": 0, "proto_err": 0, "read_err": 0,
             "write_err": 0, "eof": 0}

    writers = []
    readers = []
    try:
        for _ in range(args.conns):
            r, w = await asyncio.wait_for(
                asyncio.open_connection(args.host, args.port, limit=262144), 5.0)
            sock = w.get_extra_info("socket")
            if sock is not None:
                sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            readers.append(r)
            writers.append(w)
    except Exception as exc:
        print(f"[load] connect failed: {exc!r}", file=sys.stderr)
        for w in writers:
            w.close()
        return 2

    async def reader_loop(idx: int, reader: asyncio.StreamReader) -> None:
        try:
            while True:
                head = await reader.readexactly(4)
                n = int.from_bytes(head, "big")
                if not 3 <= n <= 65536:
                    raise ValueError(f"bad response frame length {n}")
                payload = await reader.readexactly(n)
                # day18 echo 每条响应恰好是一个 Data TLV；不是就记错误、继续读下一帧。
                if payload[0] != kTypeData or int.from_bytes(payload[1:3], "big") + 3 != n:
                    state["proto_err"] += 1
                    continue
                value = payload[3:]
                if len(value) < 8:
                    state["proto_err"] += 1
                    continue
                seq = int.from_bytes(value[:8], "big")
                if seq >= total or done[seq]:
                    state["proto_err"] += 1
                    continue
                # ---- 【P0-2】用 Value 里的唯一序号配对：同连接多包在飞 + 乱序也能算清 ----
                done[seq] = 1
                state["done"] += 1
                now = time.monotonic_ns()
                finish[seq] = now
                # ---- 【P0-3】正式口径从“预定发出时刻”起算，不是从实际 write 起算 ----
                lat_due[seq] = now - due[seq]
                lat_actual[seq] = now - actual[seq]
                if value != make_value(seq, args.payload):
                    state["mismatch"] += 1
                    continue
                valid[seq] = 1
                state["ok"] += 1
        except asyncio.CancelledError:
            raise
        except asyncio.IncompleteReadError:
            state["eof"] += 1
        except Exception as exc:  # 包括连接重置、读到不合法的响应
            state["read_err"] += 1
            print(f"[load] reader {idx} stopped: {exc!r}", file=sys.stderr)

    tasks = [asyncio.create_task(reader_loop(i, r)) for i, r in enumerate(readers)]

    async def pace(base_seq: int, count: int, phase_start: int) -> None:
        """【P0-2】按绝对时刻发：醒来后补发已到点的序号，绝不因为回包慢就把周期后移。"""
        i = 0
        while i < count:
            next_due = phase_start + i * period_ns
            now = time.monotonic_ns()
            if now < next_due:
                await asyncio.sleep((next_due - now) / 1e9)
                continue
            while i < count and phase_start + i * period_ns <= now:
                seq = base_seq + i
                due[seq] = int(phase_start + i * period_ns)
                actual[seq] = now
                writers[seq % args.conns].write(encode_data(make_value(seq, args.payload)))
                i += 1
            await asyncio.sleep(0)  # 让 reader 和其它连接有机会运行
            try:
                await writers[seq % args.conns].drain()
            except (ConnectionError, OSError):
                state["write_err"] += 1

    async def wait_done(target: int, deadline_ns: int) -> bool:
        while state["done"] < target and time.monotonic_ns() < deadline_ns:
            await asyncio.sleep(0.001)
        return state["done"] >= target

    try:
        warm_start = time.monotonic_ns() + 50_000_000  # 50ms 起步余量
        if warm_count:
            await pace(0, warm_count, warm_start)
            warm_deadline = warm_start + int(warm_count * period_ns) + args.timeout_ms * 1_000_000
            if not await wait_done(warm_count, warm_deadline):
                print(f"[load] warm-up incomplete: done={state['done']}/{warm_count}; abort", file=sys.stderr)
                return 2
            if state["ok"] != warm_count:
                print("[load] warm-up had mismatch/error; abort", file=sys.stderr)
                return 2

        warm_ok = state["ok"]
        warm_bad = state["proto_err"] + state["read_err"] + state["write_err"]
        if warm_bad:
            print("[load] warm-up had protocol/read/write errors; abort", file=sys.stderr)
            return 2
        warm_proto = state["proto_err"]
        warm_read = state["read_err"]
        warm_write = state["write_err"]
        measure_start = time.monotonic_ns() + 50_000_000
        await pace(warm_count, measured_count, measure_start)
        last_due = measure_start + int((measured_count - 1) * period_ns)
        await wait_done(total, last_due + args.timeout_ms * 1_000_000)
    finally:
        for t in tasks:
            t.cancel()
        await asyncio.gather(*tasks, return_exceptions=True)
        for w in writers:
            w.close()
        await asyncio.gather(*(w.wait_closed() for w in writers), return_exceptions=True)

    measured = range(warm_count, total)
    ok = state["ok"] - warm_ok
    got = sum(done[i] for i in measured)
    timeout = measured_count - got
    mismatch = state["mismatch"]  # warm-up 已要求全成功，所以这里就是测量窗口的
    proto_err = state["proto_err"] - warm_proto
    read_err = state["read_err"] - warm_read
    write_err = state["write_err"] - warm_write
    last_finish = max((finish[i] for i in measured if done[i]), default=0)
    wall_ns = max(1, last_finish - measure_start)
    wall_s = wall_ns / 1e9
    qps = ok / wall_s

    # ---- 【P0-3】正式 P99 用 lat_due；BAD-2 会把这里改成 lat_actual，隐藏排队 ----
    lat = sorted(lat_due[i] for i in measured if valid[i])
    lag = sorted(actual[i] - due[i] for i in measured)
    inflight = sum(lat_due[i] for i in measured if valid[i]) / wall_ns

    print(f"[load] mode=open-loop conns={args.conns} rate={args.rate:g}/s "
          f"duration={args.duration:g}s warmup={args.warmup:g}s payload={args.payload}B")
    print(f"[load] sent={measured_count} ok={ok} timeout={timeout} mismatch={mismatch} "
          f"proto_err={proto_err} read_err={read_err} write_err={write_err}")
    print(f"[load] wall={wall_s:.3f}s qps={qps:.0f} target={args.rate:g} "
          f"ratio={qps / args.rate * 100:.1f}% inflight_avg={inflight:.2f}")
    print(f"[load] latency(ms): p50={percentile(lat, 0.50):.2f} p90={percentile(lat, 0.90):.2f} "
          f"p99={percentile(lat, 0.99):.2f} max={percentile(lat, 1.0):.2f}")
    print(f"[load] send-lag(ms): p50={percentile(lag, 0.50):.2f} p99={percentile(lag, 0.99):.2f} "
          f"max={percentile(lag, 1.0):.2f}")
    passed = (ok == measured_count and timeout == 0 and mismatch == 0 and
              proto_err == 0 and read_err == 0 and write_err == 0)
    print(f"[load] RESULT {'PASS' if passed else 'FAIL'}")
    return 0 if passed else 1


def main() -> int:
    p = argparse.ArgumentParser(description="Day 18 open-loop fixed-rate load generator")
    p.add_argument("--host", default="127.0.0.1")
    p.add_argument("--port", type=int, default=9417)
    p.add_argument("--conns", type=int, default=32)
    p.add_argument("--rate", type=float, default=2000.0, help="offered requests/second (all connections)")
    p.add_argument("--duration", type=float, default=10.0, help="measured seconds")
    p.add_argument("--warmup", type=float, default=2.0, help="warm-up seconds")
    p.add_argument("--payload", type=int, default=64, help="Data Value bytes, 8..65533")
    p.add_argument("--timeout-ms", type=int, default=2000)
    args = p.parse_args()
    if args.conns <= 0 or args.rate <= 0 or args.duration <= 0 or args.warmup < 0:
        p.error("conns/rate/duration must be > 0 and warmup >= 0")
    if not 8 <= args.payload <= kMaxValue:
        p.error("payload must be in [8, 65533]")
    return asyncio.run(run(args))


if __name__ == "__main__":
    raise SystemExit(main())
