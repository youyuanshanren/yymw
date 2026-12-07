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
enum class MsgType : std::uint8_t
{
    Descriptor  = 1,  ///< body = Descriptor
    InlineCopy  = 2,  ///< body = 原始字节（小消息）
    Release     = 3,  ///< body = Descriptor（显式释放长生命周期块）
    RequestCopy = 4,  ///< 请求发布端补发拷贝
    Capability  = 5,  ///< 能力通告
    Heartbeat   = 6,
};

/************************************************************************
 * @brief   返回消息类型的可读名称字符串
 * @param   t 消息类型
 * @return  消息类型对应的名称字符串，未知类型返回 "unknown"
 * **********************************************************************
 * @remarks
 ************************************************************************/
inline const char* msg_type_name( MsgType t ) noexcept
{
    switch ( t )
    {
        case MsgType::Descriptor :
            return "descriptor";
        case MsgType::InlineCopy :
            return "inline-copy";
        case MsgType::Release :
            return "release";
        case MsgType::RequestCopy :
            return "request-copy";
        case MsgType::Capability :
            return "capability";
        case MsgType::Heartbeat :
            return "heartbeat";
        default :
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
    static constexpr char kMagic[ 4 ]      = { 'Z', 'M', 'W', '1' };
    static constexpr std::uint8_t kVersion = 1;

    char magic[ 4 ]        = { 'Z', 'M', 'W', '1' };
    std::uint8_t version   = kVersion;
    MsgType type           = MsgType::InlineCopy;
    std::uint16_t flags    = 0;
    std::uint64_t msg_id   = 0;
    std::uint32_t body_len = 0;

    /************************************************************************
     * @brief   校验 Envelope 头的 magic 与 version 是否有效
     * @return  true 表示头部 magic 与版本有效，false 表示无效
     * **********************************************************************
     * @remarks
     ************************************************************************/
    [[nodiscard]] bool valid() const noexcept
    {
        return std::memcmp( magic, kMagic, 4 ) == 0 && version == kVersion;
    }
};

inline constexpr std::size_t kEnvelopeHeaderSize = sizeof( EnvelopeHeader );

static_assert( std::is_trivially_copyable_v<EnvelopeHeader> );

/************************************************************************
 * @brief   编码 / 解码
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 * 为保持头文件可独立使用，编码函数只做声明；实现位于
 * src/shm/descriptor.cpp。
 ************************************************************************/

/************************************************************************
 * @brief   将描述符编码为 Envelope 字节串
 * @param   desc 待编码的共享内存描述符
 * @param   type 消息类型
 * @param   msg_id 消息 ID
 * @return  编码后的 Envelope 字节串
 * **********************************************************************
 * @remarks
 ************************************************************************/
std::vector<std::uint8_t> encode_descriptor( const Descriptor& desc,
                                             MsgType type,
                                             std::uint64_t msg_id );

/************************************************************************
 * @brief   将内联字节编码为 Envelope 字节串（附带 msg_id 用于去重）
 * @param   data 待编码数据起始地址
 * @param   size 待编码的字节数
 * @param   msg_id 用于去重的消息 ID
 * @return  编码后的 Envelope 字节串
 * **********************************************************************
 * @remarks
 ************************************************************************/
std::vector<std::uint8_t> encode_inline( const void* data,
                                         std::size_t size,
                                         std::uint64_t msg_id );

/************************************************************************
 * @brief   解析 Envelope 头并输出 body 起始偏移
 * @param   data Envelope 字节串起始地址
 * @param   size 字节串长度
 * @param   out_header 输出的 Envelope 头
 * @param   out_body_offset 输出的 body 起始偏移
 * @return  true 表示解析成功，false 表示解析失败
 * **********************************************************************
 * @remarks
 * 解析 Envelope 头；返回 body 起始偏移，失败返回 0
 ************************************************************************/
bool decode_header( const std::uint8_t* data,
                    std::size_t size,
                    EnvelopeHeader& out_header,
                    std::size_t& out_body_offset );

/************************************************************************
 * @brief   从 Envelope 字节串中解析出描述符和消息 ID
 * @param   data Envelope 字节串起始地址
 * @param   size 字节串长度
 * @param   out_desc 输出的描述符
 * @param   out_msg_id 输出的消息 ID
 * @param   err 可选的错误信息输出指针
 * @return  true 表示解析成功，false 表示解析失败
 * **********************************************************************
 * @remarks
 ************************************************************************/
bool decode_descriptor( const std::uint8_t* data,
                        std::size_t size,
                        Descriptor& out_desc,
                        std::uint64_t& out_msg_id,
                        std::string* err = nullptr );

}  // namespace yyshm
