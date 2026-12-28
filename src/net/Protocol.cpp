// =============================================================================
// Protocol.cpp：纯字节的编解码，不含任何网络调用。
//
// 解码顺序（【P0-3】【P0-4】）：
//   1) 不足 4 字节头         -> kNeedMore（不消费）
//   2) 读 N、ntohl、验范围   -> 非法立即 kProtocolError（不等正文）
//   3) Buffer 不足 4 + N     -> kNeedMore（不消费）
//   4) 在 payload 边界内逐个 TLV 验证 -> 任何一个越界立即 kProtocolError
//   5) 全部通过才 retrieve(4 + N)，返回 fields
// =============================================================================
#include "net/Protocol.h"

#include "base/Buffer.h"

#include <arpa/inet.h>
#include <cstring>
#include <utility>

namespace reactor {
namespace protocol {

namespace {

DecodeResult reject(std::string why) {
    DecodeResult r;
    r.status = DecodeStatus::kProtocolError;
    r.error = std::move(why);
    return r;
}

void appendU16(std::string& out, std::uint16_t v) {
    out.push_back(static_cast<char>((v >> 8) & 0xFF));   // 先发高字节
    out.push_back(static_cast<char>(v & 0xFF));
}

void appendU32(std::string& out, std::uint32_t v) {
    out.push_back(static_cast<char>((v >> 24) & 0xFF));
    out.push_back(static_cast<char>((v >> 16) & 0xFF));
    out.push_back(static_cast<char>((v >> 8) & 0xFF));
    out.push_back(static_cast<char>(v & 0xFF));
}

bool rejectEncode(std::string* error, std::string why) {
    if (error != nullptr) *error = std::move(why);
    return false;
}

bool isControl(std::uint8_t type) {
    return type == kTypePing || type == kTypePong;
}

}  // namespace

// ---- 【P1-1】【P0-2】增量解码：同一份完整输入可以在任意字节处被切开 ----
DecodeResult decodeFrame(Buffer& input) {
    // ---- 阶段 1：连 4 字节头都没到齐 ----
    if (input.readableBytes() < kFrameHeaderSize) return DecodeResult{};

    // ---- 【P0-3】读 N：memcpy 进对齐的 uint32_t，再 ntohl，绝不直接强转指针 ----
    std::uint32_t rawLength = 0;
    std::memcpy(&rawLength, input.peek(), sizeof(rawLength));
    const std::uint32_t payloadLength = ntohl(rawLength);

    if (payloadLength < kTlvHeaderSize) {
        return reject("payload length " + std::to_string(payloadLength) +
                      " below TLV header");
    }
    if (payloadLength > kMaxPayloadSize) {
        return reject("payload length " + std::to_string(payloadLength) +
                      " exceeds max " + std::to_string(kMaxPayloadSize));
    }

    // 只有 N <= 65536 后才做 size_t 加法；此时 4 + N 绝不溢出。
    const std::size_t frameSize =
        kFrameHeaderSize + static_cast<std::size_t>(payloadLength);

    // ---- 【P0-2】合法但不完整：不消费，等下一次 EPOLLIN ----
    if (input.readableBytes() < frameSize) return DecodeResult{};

    // ---- 【P0-4】payload 内部：外层 N 是边界，TLV 的 Len 必须被这个边界约束 ----
    const auto* base = reinterpret_cast<const unsigned char*>(input.peek());
    const unsigned char* payload = base + kFrameHeaderSize;
    const std::size_t n = payloadLength;

    std::size_t offset = 0;
    std::vector<Tlv> fields;
    while (offset < n) {
        if (n - offset < kTlvHeaderSize) {
            return reject("truncated TLV header at payload offset " +
                          std::to_string(offset));
        }

        const std::uint8_t type = payload[offset];
        const std::uint16_t valueLength = static_cast<std::uint16_t>(
            (static_cast<std::uint16_t>(payload[offset + 1]) << 8) |
            static_cast<std::uint16_t>(payload[offset + 2]));
        offset += kTlvHeaderSize;

        // 【P0-4】关键守卫：Len 不能大于 payload 里剩下的字节数。
        //   n 是外层边界，不是整个 Buffer 的 readableBytes()；
        //   越过 payload 去读下一帧的字节，同样算协议错误。
        if (static_cast<std::size_t>(valueLength) > n - offset) {
            return reject("TLV value length " + std::to_string(valueLength) +
                          " exceeds remaining payload " +
                          std::to_string(n - offset));
        }

        // Ping/Pong 的语义要求 Len=0；在派发前就判掉，避免半个帧产生副作用。
        if (isControl(type) && valueLength != 0) {
            return reject("control TLV must have empty value");
        }

        fields.push_back(Tlv{type,
            std::string(reinterpret_cast<const char*>(payload + offset),
                        valueLength)});
        offset += valueLength;
    }

    // ---- 【P0-2】【P0-4】只有走到这里才消费；前面任何失败都未动 readerIndex ----
    input.retrieve(frameSize);

    DecodeResult ok;
    ok.status = DecodeStatus::kFrame;
    ok.fields = std::move(fields);
    return ok;
}

// ---- 【P1-1】编码：先验字段，再拼 payload，最后套 4 字节长度头 ----
bool encodeFrame(const std::vector<Tlv>& fields, std::string& wire,
                 std::string* error) {
    wire.clear();
    if (error != nullptr) error->clear();

    if (fields.empty()) {
        return rejectEncode(error, "frame must contain at least one TLV");
    }

    std::string payload;
    for (const Tlv& field : fields) {
        if (isControl(field.type) && !field.value.empty()) {
            return rejectEncode(error, "control TLV must have empty value");
        }
        if (field.value.size() > 0xFFFFu) {
            return rejectEncode(error, "value too long for 16-bit TLV length");
        }
        // 先做减法/加法前的大小检查，不先 reserve 一个对端能撑爆的数量。
        if (payload.size() + kTlvHeaderSize + field.value.size() > kMaxPayloadSize) {
            return rejectEncode(error, "payload exceeds max " +
                                        std::to_string(kMaxPayloadSize));
        }

        payload.push_back(static_cast<char>(field.type));
        appendU16(payload, static_cast<std::uint16_t>(field.value.size()));
        payload.append(field.value);
    }

    // payload.size() 已保证 <= 65536，可安全转 uint32_t。
    wire.reserve(kFrameHeaderSize + payload.size());
    appendU32(wire, static_cast<std::uint32_t>(payload.size()));
    wire += payload;
    return true;
}

}  // namespace protocol
}  // namespace reactor
