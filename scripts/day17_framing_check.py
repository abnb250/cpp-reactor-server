#!/usr/bin/env python3
# =============================================================================
# day17_framing_check.py：Day 17 协议验收一条龙。
# 用法：python3 scripts/day17_framing_check.py [port]
#   默认 port=9417；需要先 cmake --build build -j4（服务端在 ./build/bin）。
#   环境变量 DAY17_SERVER 可指定别的服务端二进制路径。
# 跑什么：Ping/Pong、一次 send 多帧、8 个半包切点、二进制 Value、
#         最大 65536 payload、7 种非法输入后被关、正常 Ping 保持超过心跳超时、
#         静默连接被心跳踢、服务端未崩且计数吻合。
# 建议用非 ASan 构建；ASan 也能跑，只是日志更吵。
# =============================================================================
import os
import socket
import struct
import subprocess
import sys
import tempfile
import time
from pathlib import Path

T_PING = 0x01
T_PONG = 0x02
T_DATA = 0x10
MAX_PAYLOAD = 64 * 1024
HEARTBEAT_SEC = 1.5
SERVER_RUN_SEC = 10

passed = 0


def check(ok, name, detail=""):
    global passed
    if not ok:
        raise AssertionError(f"{name}: {detail}")
    passed += 1
    print(f"[PASS] {name}")


def tlv(type_, value=b""):
    return bytes([type_]) + struct.pack("!H", len(value)) + value


def frame(*fields):
    payload = b"".join(fields)
    return struct.pack("!I", len(payload)) + payload


def ping_frame():
    return frame(tlv(T_PING))


PONG_FRAME = frame(tlv(T_PONG))


def recv_exact(sock, n):
    buf = bytearray()
    while len(buf) < n:
        chunk = sock.recv(n - len(buf))
        if not chunk:
            raise ConnectionError(
                f"EOF after {len(buf)}/{n} bytes (server closed?)")
        buf.extend(chunk)
    return bytes(buf)


def recv_frame(sock):
    header = recv_exact(sock, 4)
    n = struct.unpack("!I", header)[0]
    return header + recv_exact(sock, n)


def parse_frame(wire):
    """把一帧解析成 [(type, value)]，顺便验证外层与 TLV 内层长度。"""
    n = struct.unpack("!I", wire[:4])[0]
    if len(wire) != 4 + n:
        raise AssertionError(f"bad frame length: declared={n}, got={len(wire)}")
    payload = wire[4:]
    fields = []
    off = 0
    while off < n:
        if n - off < 3:
            raise AssertionError("truncated TLV header in reply")
        type_ = payload[off]
        length = struct.unpack("!H", payload[off + 1:off + 3])[0]
        off += 3
        if length > n - off:
            raise AssertionError("TLV length exceeds reply payload")
        fields.append((type_, payload[off:off + length]))
        off += length
    return fields


def connect(port):
    sock = socket.create_connection(("127.0.0.1", port), timeout=2.0)
    sock.settimeout(1.5)
    return sock


def closed_soon(sock):
    """期待服务端关闭：读到 EOF 或 RST 算关；超时或有回复都算失败。"""
    try:
        while True:
            data = sock.recv(4096)
            if data == b"":
                return True
            return False          # 坏输入不应有协议回复
    except (ConnectionResetError, BrokenPipeError):
        return True
    except socket.timeout:
        return False


def wait_ready(proc, port):
    deadline = time.monotonic() + 4.0
    while time.monotonic() < deadline:
        if proc.poll() is not None:
            raise RuntimeError(f"server exited early, rc={proc.returncode}")
        try:
            with socket.create_connection(("127.0.0.1", port), timeout=0.2):
                pass                  # 探活后立即关闭；不发字节，不算帧
            return
        except OSError:
            time.sleep(0.05)
    raise RuntimeError("server did not listen in 4s")


def test_one_ping(port):
    s = connect(port)
    s.sendall(ping_frame())
    reply = recv_frame(s)
    s.close()
    check(parse_frame(reply) == [(T_PONG, b"")],
          "ping -> pong (framed)", reply.hex(" "))


def test_sticky_pings(port):
    s = connect(port)
    s.sendall(ping_frame() * 3)    # 一次 send 写 21 字节，三帧
    replies = [recv_frame(s) for _ in range(3)]
    s.close()
    check(all(parse_frame(r) == [(T_PONG, b"")] for r in replies),
          "sticky 3 ping frames in one send -> 3 pongs")


def test_sticky_data(port):
    s = connect(port)
    s.sendall(frame(tlv(T_DATA, b"one")) +
              frame(tlv(T_DATA, b"two")) +
              frame(tlv(T_DATA, b"three")))
    replies = [parse_frame(recv_frame(s)) for _ in range(3)]
    s.close()
    values = [value for fields in replies
              if len(fields) == 1 and fields[0][0] == T_DATA
              for value in [fields[0][1]]]
    # 业务线程池并发算，响应可能乱序；按集合比较，不假设顺序。
    check(sorted(values) == sorted([b"one", b"two", b"three"]),
          "sticky 3 Data frames -> 3 framed echoes (order not promised)",
          repr(values))


def test_half_packets(port):
    wire = frame(tlv(T_DATA, b"half-packet"))
    cuts = (1, 2, 3, 4, 5, 7, 10, len(wire) - 1)
    for cut in cuts:
        s = connect(port)
        s.sendall(wire[:cut])
        s.settimeout(0.08)
        try:
            early = s.recv(1)
        except socket.timeout:
            early = None
        if early is not None:
            s.close()
            raise AssertionError(f"cut={cut}: early reply/close {early!r}")
        s.settimeout(2.0)
        s.sendall(wire[cut:])
        fields = parse_frame(recv_frame(s))
        s.close()
        if fields != [(T_DATA, b"half-packet")]:
            raise AssertionError(f"cut={cut}: bad reply {fields!r}")
    check(True, f"half-packet at {len(cuts)} cuts -> wait, then one echo")


def test_binary_value(port):
    value = b"a\x00b\nc\xff"
    s = connect(port)
    s.sendall(frame(tlv(T_DATA, value)))
    fields = parse_frame(recv_frame(s))
    s.close()
    check(fields == [(T_DATA, value)],
          "binary Value with NUL/newline/0xff preserved")


def test_max_payload(port):
    value = b"x" * (MAX_PAYLOAD - 3)          # 单 TLV: 3 字节头 + Value
    payload = tlv(T_DATA, value)
    assert len(payload) == MAX_PAYLOAD
    s = connect(port)
    s.settimeout(5.0)
    s.sendall(frame(payload))
    reply = recv_frame(s)
    s.close()
    check(reply == frame(payload),
          "payload exactly 65536 bytes is accepted and echoed")


def test_bad_inputs(port):
    bad = [
        ("zero payload length", struct.pack("!I", 0)),
        ("payload length below TLV header",
         struct.pack("!I", 2) + b"\x01\x00"),
        ("length 65537 from 4-byte header",
         struct.pack("!I", MAX_PAYLOAD + 1)),
        ("length 0xffffffff from 4-byte header",
         struct.pack("!I", 0xFFFFFFFF)),
        ("inner TLV len 0xffff > remaining payload",
         frame(bytes.fromhex("10 FF FF"))),
        ("trailing 1 byte cannot form TLV header",
         frame(bytes.fromhex("10 00 00 99"))),
        ("nonempty Ping control TLV",
         frame(tlv(T_PING, b"x"))),
    ]
    for name, wire in bad:
        s = connect(port)
        s.sendall(wire)
        closed = closed_soon(s)
        s.close()
        check(closed, f"reject and close: {name}")


def test_silent_heartbeat(port):
    s = connect(port)
    s.settimeout(4.0)
    started = time.monotonic()
    closed = closed_soon(s)
    elapsed = time.monotonic() - started
    s.close()
    check(closed and 1.0 <= elapsed <= 4.0,
          "silent client is closed by idle heartbeat",
          f"closed={closed} elapsed={elapsed:.2f}s")


def test_keepalive(port):
    s = connect(port)
    for _ in range(6):               # 0.4s 一次，总时长 2.0s > 1.5s 超时
        s.sendall(ping_frame())
        if parse_frame(recv_frame(s)) != [(T_PONG, b"")]:
            s.close()
            raise AssertionError("bad pong while heartbeating")
        time.sleep(0.4)
    s.close()
    check(True, "framed ping every 0.4s keeps connection beyond 1.5s timeout")


def test_server_alive(port):
    s = connect(port)
    s.sendall(ping_frame())
    reply = recv_frame(s)
    s.close()
    check(parse_frame(reply) == [(T_PONG, b"")],
          "server still accepts valid Ping after rejecting bad clients")


def main():
    port = int(sys.argv[1]) if len(sys.argv) > 1 else 9417
    binary = Path(os.environ.get(
        "DAY17_SERVER", "./build/bin/day17_framing_server"))
    if not binary.is_file():
        print(f"[FAIL] missing server binary: {binary}", file=sys.stderr)
        return 1

    log_dir = Path(tempfile.gettempdir()) / "day17_framing"
    log_dir.mkdir(parents=True, exist_ok=True)
    log_path = log_dir / "server.log"
    log_file = open(log_path, "w", encoding="utf-8")
    proc = subprocess.Popen(
        [str(binary), str(port), "2", str(HEARTBEAT_SEC), str(SERVER_RUN_SEC)],
        stdout=log_file, stderr=subprocess.STDOUT)

    log_text = ""
    failed = False
    try:
        wait_ready(proc, port)
        test_one_ping(port)
        test_sticky_pings(port)
        test_sticky_data(port)
        test_half_packets(port)
        test_binary_value(port)
        test_max_payload(port)
        test_bad_inputs(port)       # 7 个独立连接，各应被关
        test_keepalive(port)
        test_silent_heartbeat(port)
        test_server_alive(port)

        rc = proc.wait(timeout=SERVER_RUN_SEC + 5)
        log_file.flush()
        log_text = log_path.read_text(encoding="utf-8", errors="replace")
        check(rc == 0, "server exits cleanly after runSeconds", f"rc={rc}")
        # 帧数：1 + 3 + 3 + 8 + 1 + 1 + 6 + 1 = 24；坏连接 7 条只增 errors。
        check("frames=24 errors=7" in log_text,
              "protocol stats: frames=24 errors=7")
        check("pings=11 idleClosed=1" in log_text,
              "heartbeat stats: pings=11 idleClosed=1")
    except Exception as exc:        # 测试脚本要给出 FAIL 而不是 traceback 当结论
        failed = True
        print(f"[FAIL] {type(exc).__name__}: {exc}")
    finally:
        if proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(timeout=3)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()
        log_file.close()
        if not log_text and log_path.exists():
            log_text = log_path.read_text(encoding="utf-8", errors="replace")

    print(f"--- server log: {log_path} ---")
    for line in log_text.splitlines():
        if "[protocol]" in line or "[heartbeat]" in line:
            print(line)
    if failed:
        print("[RESULT] FAIL")
        return 1
    print(f"[RESULT] PASS ({passed} checks)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
