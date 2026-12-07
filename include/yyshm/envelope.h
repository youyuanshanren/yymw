/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   控制面消息类型（External 模式）
 * @file    envelope.h
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

#pragma once

#include <cstdint>
#include <cstring>
#include <string>
#include <type_traits>
#include <vector>

#include "yyshm/descriptor.h"

namespace yyshm {

/************************************************************************
 * @brief   控制面消息类型（External 模式）
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/
enum class MsgType : std::uint8_t {
    Descriptor = 1,   ///< body = Descriptor
    InlineCopy = 2,   ///< body = 原始字节（小消息）
    Release = 3,      ///< body = Descriptor（显式释放长生命周期块）
    RequestCopy = 4,  ///< 请求发布端补发拷贝
    Capability = 5,   ///< 能力通告
    Heartbeat = 6,
};

inline const char* msg_type_name(MsgType t) noexcept
{
    switch (t) {
        case MsgType::Descriptor:
            return "descriptor";
        case MsgType::InlineCopy:
            return "inline-copy";
        case MsgType::Release:
            return "release";
        case MsgType::RequestCopy:
            return "request-copy";
        case MsgType::Capability:
            return "capability";
        case MsgType::Heartbeat:
            return "heartbeat";
        default:
            return "unknown";
    }
}

/************************************************************************
 * @brief   控制面消息头
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 *   0        4      5      6        8                 16
 *   +--------+------+------+--------+-----------------+--------------+
 *   | "YYMW1" | ver  | type | flags  | msg_id (u64)    | body_len(u32)|
 *   +--------+------+------+--------+-----------------+--------------+
 ************************************************************************/
struct EnvelopeHeader
{
    static constexpr char kMagic[4] = {'Z', 'M', 'W', '1'};
    static constexpr std::uint8_t kVersion = 1;

    char magic[4] = {'Z', 'M', 'W', '1'};
    std::uint8_t version = kVersion;
    MsgType type = MsgType::InlineCopy;
    std::uint16_t flags = 0;
    std::uint64_t msg_id = 0;
    std::uint32_t body_len = 0;

    [[nodiscard]] bool valid() const noexcept
    {
        return std::memcmp(magic, kMagic, 4) == 0 && version == kVersion;
    }
};

inline constexpr std::size_t kEnvelopeHeaderSize = sizeof(EnvelopeHeader);

static_assert(std::is_trivially_copyable_v<EnvelopeHeader>);

/************************************************************************
 * @brief   编码 / 解码
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 * 为保持头文件可独立使用，编码函数只做声明；实现位于
 * src/shm/descriptor.cpp。
 ************************************************************************/

/// 将描述符编码为 Envelope 字节串
std::vector<std::uint8_t> encode_descriptor(const Descriptor& desc, MsgType type,
                                            std::uint64_t msg_id);

/// 将内联字节编码为 Envelope 字节串（附带 msg_id 用于去重）
std::vector<std::uint8_t> encode_inline(const void* data, std::size_t size, std::uint64_t msg_id);

/// 解析 Envelope 头；返回 body 起始偏移，失败返回 0
bool decode_header(const std::uint8_t* data, std::size_t size, EnvelopeHeader& out_header,
                   std::size_t& out_body_offset);

/// 从 Envelope 中解析描述符
bool decode_descriptor(const std::uint8_t* data, std::size_t size, Descriptor& out_desc,
                       std::uint64_t& out_msg_id, std::string* err = nullptr);

}  // namespace yyshm
