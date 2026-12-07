/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   线协议帧编解码（DESIGN §6.1）。显式小端序列化，禁止 memcpy
 * 结构体上线。
 * @file    frame_codec.h
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

#pragma once
// 线协议帧编解码（DESIGN §6.1）。显式小端序列化，禁止 memcpy 结构体上线。
//
// 帧头 24 字节：
//   magic u16 | version u8 | type u8 | flags u8 | reserved u8
//   topic_len u16 | corr_id u32 | seq u32 | payload_len u32 | crc32 u32
//   topic bytes | payload bytes
// crc32 覆盖 topic + payload（头部自身除外）。
#include <cstdint>
#include <string>

#include "common.h"

namespace yymw {
namespace core {

constexpr std::uint16_t kFrameMagic    = 0x594D;  // "YM"
constexpr std::uint8_t kFrameVersion   = 1;
constexpr std::size_t kFrameHeaderSize = 24;
constexpr std::size_t kUuidSize        = 16;

enum MsgType : std::uint8_t
{
    MSG_HELLO         = 1,
    MSG_WELCOME       = 2,
    MSG_SUB           = 3,
    MSG_UNSUB         = 4,
    MSG_DATA          = 5,
    MSG_RPC_REQ       = 6,
    MSG_RPC_REP       = 7,
    MSG_PING          = 8,
    MSG_PONG          = 9,
    MSG_BYE           = 10,
    MSG_DENY          = 11,
    MSG_PUB_ADVERTISE = 12,
    MSG_SVC_ADVERTISE = 13,
    MSG_SHM_DATA = 14,  ///< 同机零拷贝：携带共享内存描述符的数据帧（DESIGN §7）
};

// 能力位
constexpr std::uint32_t kCapShm   = 1u;
constexpr std::uint32_t kCapWs    = 2u;
constexpr std::uint32_t kCapMcast = 4u;
constexpr std::uint32_t kCapIpc   = 8u;  ///< 同机 UDS 数据通道（DESIGN §6.2）

// 传输位（订阅者声明期望通道）
constexpr std::uint8_t kTransTcp   = 1u;
constexpr std::uint8_t kTransUdp   = 2u;
constexpr std::uint8_t kTransWs    = 4u;
constexpr std::uint8_t kTransShm   = 8u;
constexpr std::uint8_t kTransMcast = 16u;

struct Frame
{
    std::uint8_t type     = 0;
    std::uint8_t flags    = 0;
    std::uint32_t corr_id = 0;
    std::uint64_t seq     = 0;
    std::string topic;
    std::string payload;
};

// 编码整帧（含头）。seq 低 32 位写入头部，高 32 位通过 payload 内 src
// 承载（DATA）或忽略。
/************************************************************************
 * @brief   encode frame
 * @param   f
 * @return  std::string
 * **********************************************************************
 * @remarks
 ************************************************************************/
std::string encode_frame( const Frame& f );

enum class DecodeStatus : std::uint8_t
{
    Ok,
    NeedMore,
    Bad
};

// 从累积缓冲解析一帧；成功回填 out 并置 consumed。Bad
// 表示数据损坏（应断开连接）。
/************************************************************************
 * @brief   decode frame
 * @param   data
 * @param   len
 * @param   max_frame
 * @param   out
 * @param   consumed
 * @return  DecodeStatus
 * **********************************************************************
 * @remarks
 ************************************************************************/
DecodeStatus decode_frame( const char* data,
                           std::size_t len,
                           std::size_t max_frame,
                           Frame& out,
                           std::size_t& consumed );

// ---- 载荷构造/解析 ----
// HELLO/WELCOME: name_len u8 | name | uuid16 | host_id(u16+bytes) | caps u32 |
// endpoint(u16+bytes)
//                 | udp_endpoint(u16+bytes, 可选尾字段, 缺省=空)
//                 | ipc_endpoint(u16+bytes, 可选尾字段, 缺省=空)  //
//                 "ipc/<socket 路径>"
/************************************************************************
 * @brief   encode hello
 * @param   name
 * @param   uuid_hex
 * @param   host_id
 * @param   caps
 * @param   endpoint
 * @param   udp_endpoint
 * @param   ipc_endpoint
 * @return  std::string
 * **********************************************************************
 * @remarks
 ************************************************************************/
std::string encode_hello( const std::string& name,
                          const std::string& uuid_hex,
                          const std::string& host_id,
                          std::uint32_t caps,
                          const std::string& endpoint,
                          const std::string& udp_endpoint = {},
                          const std::string& ipc_endpoint = {} );

struct HelloInfo
{
    std::string name;
    std::string uuid_hex;
    std::string host_id;
    std::uint32_t caps = 0;
    std::string endpoint;
    std::string
        udp_endpoint;  // 对端 UDP 单播通告端点（"udp/ip:port"；空=未启用）
    std::string ipc_endpoint;  // 对端 UDS 通告端点（"ipc/<路径>"；空=未启用）
};

/************************************************************************
 * @brief   decode hello
 * @param   p
 * @param   out
 * @return  true
 * @return  false
 * **********************************************************************
 * @remarks
 ************************************************************************/
bool decode_hello( const std::string& p, HelloInfo& out );

// SUB: topic(u16+bytes) | rel u8 | transports u8 | prio u8 | deadline u16 |
// seq_hint u32
/************************************************************************
 * @brief   encode sub
 * @param   pattern
 * @param   reliability
 * @param   transports
 * @param   priority
 * @param   deadline_ms
 * @return  std::string
 * **********************************************************************
 * @remarks
 ************************************************************************/
std::string encode_sub( const std::string& pattern,
                        std::uint8_t reliability,
                        std::uint8_t transports,
                        std::uint8_t priority,
                        std::uint16_t deadline_ms );

struct SubInfo
{
    std::string pattern;
    std::uint8_t reliability  = 1;
    std::uint8_t transports   = kTransTcp;
    std::uint8_t priority     = 5;
    std::uint16_t deadline_ms = 0;
};

/************************************************************************
 * @brief   decode sub
 * @param   p
 * @param   out
 * @return  true
 * @return  false
 * **********************************************************************
 * @remarks
 ************************************************************************/
bool decode_sub( const std::string& p, SubInfo& out );

// UNSUB: topic(u16+bytes)
/************************************************************************
 * @brief   encode unsub
 * @param   pattern
 * @return  std::string
 * **********************************************************************
 * @remarks
 ************************************************************************/
std::string encode_unsub( const std::string& pattern );
/************************************************************************
 * @brief   decode unsub
 * @param   p
 * @param   pattern
 * @return  true
 * @return  false
 * **********************************************************************
 * @remarks
 ************************************************************************/
bool decode_unsub( const std::string& p, std::string& pattern );

// DATA: src uuid16 | user bytes
/************************************************************************
 * @brief   encode data payload
 * @param   src_uuid_hex
 * @param   data
 * @param   len
 * @return  std::string
 * **********************************************************************
 * @remarks
 ************************************************************************/
std::string encode_data_payload( const std::string& src_uuid_hex,
                                 const void* data,
                                 std::size_t len );
/************************************************************************
 * @brief   split data payload
 * @param   p
 * @param   src_uuid_hex
 * @param   body
 * @return  true
 * @return  false
 * **********************************************************************
 * @remarks
 ************************************************************************/
bool split_data_payload( const std::string& p,
                         std::string& src_uuid_hex,
                         std::string& body );

// SHM_DATA: src uuid16 | yyshm::Descriptor 定长字节（仅同机传递，同 ABI
// 直存，DESIGN §7）
/************************************************************************
 * @brief   encode shm payload
 * @param   src_uuid_hex
 * @param   desc_bytes
 * @param   desc_len
 * @return  std::string
 * **********************************************************************
 * @remarks
 ************************************************************************/
std::string encode_shm_payload( const std::string& src_uuid_hex,
                                const void* desc_bytes,
                                std::size_t desc_len );
/************************************************************************
 * @brief   split shm payload
 * @param   p
 * @param   src_uuid_hex
 * @param   desc_bytes
 * @return  true
 * @return  false
 * **********************************************************************
 * @remarks
 ************************************************************************/
bool split_shm_payload( const std::string& p,
                        std::string& src_uuid_hex,
                        std::string& desc_bytes );

// RPC_REQ: src uuid16 | request bytes（service 走帧 topic，call id 走帧
// corr_id）
/************************************************************************
 * @brief   encode rpc req
 * @param   src_uuid_hex
 * @param   request
 * @return  std::string
 * **********************************************************************
 * @remarks
 ************************************************************************/
std::string encode_rpc_req( const std::string& src_uuid_hex,
                            const std::string& request );
/************************************************************************
 * @brief   split rpc req
 * @param   p
 * @param   src_uuid_hex
 * @param   request
 * @return  true
 * @return  false
 * **********************************************************************
 * @remarks
 ************************************************************************/
bool split_rpc_req( const std::string& p,
                    std::string& src_uuid_hex,
                    std::string& request );
// RPC_REP: status u8 | reply bytes（status 数值 == yymw::RpcStatus，DESIGN §8）
/************************************************************************
 * @brief   encode rpc rep
 * @param   status
 * @param   reply
 * @return  std::string
 * **********************************************************************
 * @remarks
 ************************************************************************/
std::string encode_rpc_rep( std::uint8_t status, const std::string& reply );
/************************************************************************
 * @brief   parse rpc rep
 * @param   p
 * @param   status
 * @param   reply
 * @return  true
 * @return  false
 * **********************************************************************
 * @remarks
 ************************************************************************/
bool parse_rpc_rep( const std::string& p,
                    std::uint8_t& status,
                    std::string& reply );

}  // namespace core
}  // namespace yymw
