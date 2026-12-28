// =============================================================================
// day17_protocol_test.cpp：纯内存里的分帧/TLV 判据。
// 构建：cmake --build build -j4，然后 ./build/bin/day17_protocol_test
// 不链 socket、不起线程；只依赖 Buffer 和 Protocol。
// =============================================================================
#include "base/Buffer.h"
#include "net/Protocol.h"

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

using namespace reactor;
using namespace reactor::protocol;

namespace {

int g_checks = 0;
int g_failed = 0;

void expect(bool ok, const char* name) {
    ++g_checks;
    if (ok) {
        std::printf("[PASS] %s\n", name);
    } else {
        ++g_failed;
        std::printf("[FAIL] %s\n", name);
    }
}

std::string encodeOrDie(const std::vector<Tlv>& fields) {
    std::string wire;
    std::string error;
    if (!encodeFrame(fields, wire, &error)) {
        std::fprintf(stderr, "helper encode failed: %s\n", error.c_str());
        return {};
    }
    return wire;
}

std::string header(std::uint32_t n) {
    std::string h;
    h.push_back(static_cast<char>((n >> 24) & 0xFF));
    h.push_back(static_cast<char>((n >> 16) & 0xFF));
    h.push_back(static_cast<char>((n >> 8) & 0xFF));
    h.push_back(static_cast<char>(n & 0xFF));
    return h;
}

DecodeResult decodeWith(Buffer& buf, const std::string& bytes) {
    buf.append(bytes.data(), bytes.size());
    return decodeFrame(buf);
}

}  // namespace

int main() {
    // ---- 判据 1：线格式一个字节都不能错 ----
    const std::string ping = encodeOrDie({{kTypePing, {}}});
    const std::string pong = encodeOrDie({{kTypePong, {}}});
    const std::string hi = encodeOrDie({{kTypeData, "hi"}});
    expect(ping == std::string("\x00\x00\x00\x03\x01\x00\x00", 7) &&
           pong == std::string("\x00\x00\x00\x03\x02\x00\x00", 7) &&
           hi == std::string("\x00\x00\x00\x05\x10\x00\x02hi", 9),
           "wire-format");

    // ---- 判据 2：成功解码一帧，fields 正确，Buffer 正好消费完 ----
    {
        Buffer buf;
        auto r = decodeWith(buf, hi);
        expect(r.status == DecodeStatus::kFrame && r.fields.size() == 1 &&
               r.fields[0].type == kTypeData && r.fields[0].value == "hi" &&
               buf.readableBytes() == 0,
               "frame-roundtrip-and-consume");
    }

    // ---- 判据 3：三帧粘在一起，for 循环必须拆出三帧；每帧只吃自己的 ----
    {
        const std::string wire =
            encodeOrDie({{kTypeData, "one"}}) +
            encodeOrDie({{kTypeData, "two"}}) +
            encodeOrDie({{kTypeData, "three"}});
        Buffer buf;
        buf.append(wire.data(), wire.size());
        std::vector<std::string> got;
        while (buf.readableBytes() > 0) {
            auto r = decodeFrame(buf);
            if (r.status != DecodeStatus::kFrame || r.fields.size() != 1) break;
            got.push_back(r.fields[0].value);
        }
        expect(got == std::vector<std::string>({"one", "two", "three"}) &&
               buf.readableBytes() == 0,
               "sticky-three-frames");
    }

    // ---- 判据 4：在每一个字节切点喂半包，必须原样 NeedMore，凑齐才成功 ----
    {
        const std::string wire = encodeOrDie({{kTypeData, "half-packet"}});
        bool ok = true;
        for (std::size_t cut = 0; cut < wire.size(); ++cut) {
            Buffer buf;
            auto first = decodeWith(buf, wire.substr(0, cut));
            if (first.status != DecodeStatus::kNeedMore ||
                buf.readableBytes() != cut) {
                ok = false;
                break;
            }
            auto second = decodeWith(buf, wire.substr(cut));
            if (second.status != DecodeStatus::kFrame ||
                second.fields.size() != 1 ||
                second.fields[0].value != "half-packet" ||
                buf.readableBytes() != 0) {
                ok = false;
                break;
            }
        }
        expect(ok, "half-packet-at-every-cut");
    }

    // ---- 判据 5：刚好到上限能编能解；多 1 字节编码拒绝，wire 必须清空 ----
    {
        const std::string maxValue(kMaxTlvValueSize, 'x');
        std::string wire;
        std::string error;
        const bool encoded = encodeFrame({{kTypeData, maxValue}}, wire, &error);
        bool decoded = false;
        if (encoded) {
            Buffer buf;
            buf.append(wire.data(), wire.size());
            auto r = decodeFrame(buf);
            decoded = r.status == DecodeStatus::kFrame &&
                      r.fields.size() == 1 &&
                      r.fields[0].value.size() == maxValue.size() &&
                      buf.readableBytes() == 0;
        }
        expect(encoded && wire.size() == kFrameHeaderSize + kMaxPayloadSize &&
               error.empty() && decoded,
               "max-frame-boundary-accepted");

        std::string stale = "stale";
        error.clear();
        const bool tooLarge = encodeFrame(
            {{kTypeData, std::string(kMaxTlvValueSize + 1, 'x')}},
            stale, &error);
        expect(!tooLarge && stale.empty() && !error.empty(),
               "encode-over-limit-rejected");
    }

    // ---- 判据 6：零长度 payload（外层长度 0）立即协议错误，不消费 ----
    {
        Buffer buf;
        auto r = decodeWith(buf, header(0));
        expect(r.status == DecodeStatus::kProtocolError &&
               buf.readableBytes() == 4,
               "reject-zero-payload");
    }

    // ---- 判据 7：65537 超上限、0xFFFFFFFF，只给 4 字节头就必须拒 ----
    {
        Buffer a;
        auto ra = decodeWith(a, header(kMaxPayloadSize + 1));
        Buffer b;
        auto rb = decodeWith(b, header(0xFFFFFFFFu));
        expect(ra.status == DecodeStatus::kProtocolError &&
               rb.status == DecodeStatus::kProtocolError &&
               a.readableBytes() == 4 && b.readableBytes() == 4,
               "reject-over-limit-from-header");
    }

    // ---- 判据 8：外层长度合法=3，但内层 Len=0xFFFF 超过剩余 0 ----
    {
        Buffer buf;
        const std::string wire =
            header(3) + std::string("\x10\xFF\xFF", 3);
        auto r = decodeWith(buf, wire);
        expect(r.status == DecodeStatus::kProtocolError &&
               buf.readableBytes() == wire.size(),
               "reject-tlv-length-overflow");
    }

    // ---- 判据 9：payload 里 TLV 后面剩 1 个字节，凑不成 TLV 头 ----
    {
        Buffer buf;
        const std::string wire =
            header(4) + std::string("\x10\x00\x00\x99", 4);
        auto r = decodeWith(buf, wire);
        expect(r.status == DecodeStatus::kProtocolError,
               "reject-trailing-partial-tlv");
    }

    // ---- 判据 10：Ping 带非空 Value 也是协议错误（结构对、语义不对）----
    {
        Buffer buf;
        const std::string wire =
            header(4) + std::string("\x01\x00\x01x", 4);
        auto r = decodeWith(buf, wire);
        expect(r.status == DecodeStatus::kProtocolError,
               "reject-nonempty-control");
    }

    // ---- 判据 11：多 TLV、二进制 Value（含 '\0' 和 '\n'）原样往返 ----
    {
        const std::string binary("a\0b\n\xff", 5);
        const std::string wire =
            encodeOrDie({{kTypeData, binary}, {0x7F, "xyz"}});
        Buffer buf;
        auto r = decodeWith(buf, wire);
        expect(r.status == DecodeStatus::kFrame && r.fields.size() == 2 &&
               r.fields[0].value == binary &&
               r.fields[1].type == 0x7F && r.fields[1].value == "xyz",
               "binary-multi-tlv-roundtrip");
    }

    // ---- 判据 12：非法/空的字段序列在编码阶段被拒绝 ----
    {
        std::string wire = "stale";
        std::string error;
        const bool empty = encodeFrame({}, wire, &error);
        const bool pingWithValue =
            encodeFrame({{kTypePing, "x"}}, wire, &error);
        expect(!empty && !pingWithValue && wire.empty() && !error.empty(),
               "encode-rejects-empty-and-nonempty-control");
    }

    // ---- 判据 13：合法帧之后还有半个下一帧：只消费第一帧，留下残余 ----
    {
        const std::string first = encodeOrDie({{kTypeData, "first"}});
        Buffer buf;
        auto r = decodeWith(buf, first + std::string("\x00\x00", 2));
        expect(r.status == DecodeStatus::kFrame &&
               r.fields.size() == 1 && r.fields[0].value == "first" &&
               buf.readableBytes() == 2,
               "leave-next-partial-frame-untouched");
    }

    if (g_failed == 0) {
        std::printf("[RESULT] PASS (%d checks)\n", g_checks);
        return 0;
    }
    std::printf("[RESULT] FAIL (%d failed / %d checks)\n", g_failed, g_checks);
    return 1;
}
