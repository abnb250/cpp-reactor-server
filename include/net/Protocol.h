// =============================================================================
// Protocol.h：长度前缀帧 + TLV 的纯协议层。
//
// 它只认识 Buffer 里的字节，不认识 fd、EventLoop、TcpConnection。
// 这样 decodeFrame 可以脱离网络单测，也强迫"业务语义"留在 TcpServer。
// =============================================================================
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace reactor {

class Buffer;

namespace protocol {

// // ---- 【P1-1】线格式常量：数字就是协议本身，别在实现里散落魔法数 ----
// constexpr std::size_t kFrameHeaderSize = 4;                 // uint32 长度字段
// constexpr std::size_t kTlvHeaderSize = 3;                   // Type(1) + Len(2)
// constexpr std::uint32_t kMaxPayloadSize = 64u * 1024u;      // 一帧 payload 的上限
// constexpr std::size_t kMaxTlvValueSize =
//     static_cast<std::size_t>(kMaxPayloadSize) - kTlvHeaderSize;  // 单 TLV 的最大 Value
constexpr std::size_t kFrameHeaderSize = 4;
constexpr std::size_t kTlvHeaderSize = 3;
constexpr std::uint32_t kMaxPayloadSize = 64u * 1024u;
constexpr std::size_t kMaxTlvValueSize =
    static_cast<std::size_t>(kMaxPayloadSize) - kTlvHeaderSize;

// ---- Type 是本项目自定义的，不是哪份国际标准；1 字节仅存 Type 编号 ----
// constexpr std::uint8_t kTypePing = 0x01;   // 空 Value；客户端 -> 服务端
// constexpr std::uint8_t kTypePong = 0x02;   // 空 Value；服务端 -> 客户端
// constexpr std::uint8_t kTypeData = 0x10;   // Value 是业务字节（可含 '\0'、'\n'）
constexpr std::uint8_t kTypePing = 0x01;
constexpr std::uint8_t kTypePong = 0x02;
constexpr std::uint8_t kTypeData = 0x10;

// ---- 一个解析好的 TLV；value 已经是拷贝，生命周期归调用方 ----
// struct Tlv {
//     std::uint8_t type = 0;
//     std::string value;
// };
struct Tlv{
    std::uint8_t type = 0;
    std::string value;
};

// ---- 【P0-2】解析器的三种结局：完整一帧 / 字节不够 / 协议错误 ----
// enum class DecodeStatus {
//     kFrame,          // 成功；恰好消费了一帧，fields 有效
//     kNeedMore,       // 不完整；一个字节都不消费，等下次可读事件
//     kProtocolError   // 长度或结构非法；同样不消费，调用方负责关连接
// };

// struct DecodeResult {
//     DecodeStatus status = DecodeStatus::kNeedMore;
//     std::vector<Tlv> fields;   // 仅 kFrame 有意义
//     std::string error;         // 仅 kProtocolError 有意义，写日志用
// };

enum class DecodeStatus{
    kFrame,
    kNeedMore,
    kProtocolError
};

struct DecodeResult{
    DecodeStatus status = DecodeStatus::kNeedMore;
    std::vector<Tlv> fields;
    std::string error;
};

// ---- 【P1-1】从 input 最前面尝试拆恰好一帧；成功才消费 ----
// DecodeResult decodeFrame(Buffer& input);

// ---- 【P1-1】把字段序列编码成完整帧（4 字节长度 + payload）----
// 成功：返回 true，wire 是完整帧；失败：返回 false，wire 被清空，error（若给）说明原因。
// 失败只表示"这组字段无法合法编码"，不会抛异常给网络回调。
// bool encodeFrame(const std::vector<Tlv>& fields, std::string& wire,
                //  std::string* error = nullptr);

DecodeResult decodeFrame(Buffer& input);

bool encodeFrame(const std::vector<Tlv>& fields, std::string& wire,
                std::string* error = nullptr);

}  // namespace protocol
}  // namespace reactor
