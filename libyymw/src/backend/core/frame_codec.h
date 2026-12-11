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
 * 帧头 24 字节：
 *   magic u16 | version u8 | type u8 | flags u8 | reserved u8
 *   topic_len u16 | corr_id u32 | seq u32 | payload_len u32 | crc32 u32
 *   topic bytes | payload bytes
 * crc32 覆盖 topic + payload（头部自身除外）。
 ************************************************************************/

#pragma once

#include <cstdint>
#include <string>

#include "common.h"

namespace yymw {
namespace core {

constexpr std::uint16_t kFrameMagic    = 0x594D;  // "YM"
constexpr std::uint8_t kFrameVersion   = 1;
constexpr std::size_t kFrameHeaderSize = 24;
constexpr std::size_t kUuidSize        = 16;

/************************************************************************
 * @brief   帧消息类型
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/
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

/************************************************************************
 * @brief   能力位
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/
constexpr std::uint32_t kCapShm   = 1u;
constexpr std::uint32_t kCapWs    = 2u;
constexpr std::uint32_t kCapMcast = 4u;
constexpr std::uint32_t kCapIpc   = 8u;  ///< 同机 UDS 数据通道（DESIGN §6.2）
constexpr std::uint32_t kCapRouter    = 16u;  ///< 中心路由节点（DESIGN §18）
constexpr std::uint32_t kCapRelay     = 32u;  ///< 具备 relay 扇出能力（DESIGN §18.3）
constexpr std::uint32_t kCapDirectory = 64u;  ///< 具备目录/可观测能力（DESIGN §18.5）

/************************************************************************
 * @brief   传输位（订阅者声明期望通道）
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/
constexpr std::uint8_t kTransTcp   = 1u;
constexpr std::uint8_t kTransUdp   = 2u;
constexpr std::uint8_t kTransWs    = 4u;
constexpr std::uint8_t kTransShm   = 8u;
constexpr std::uint8_t kTransMcast = 16u;

/************************************************************************
 * @brief   线协议帧（解码后的内存表示）
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/
struct Frame
{
    std::uint8_t type     = 0;
    std::uint8_t flags    = 0;
    std::uint32_t corr_id = 0;
    std::uint64_t seq     = 0;
    std::string topic;
    std::string payload;
};

/************************************************************************
 * @brief   将帧编码为线协议字节序列（含帧头）
 * @param   f 待编码的帧
 * @return  返回编码后的字节字符串
 * **********************************************************************
 * @remarks
 * seq 低 32 位写入帧头，高 32 位通过 payload 内 src 承载（DATA）或忽略
 ************************************************************************/
std::string encodeFrame( const Frame& f );

/************************************************************************
 * @brief   帧解析结果状态
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/
enum class DecodeStatus : std::uint8_t
{
    Ok,
    NeedMore,
    Bad
};

/************************************************************************
 * @brief   从累积缓冲解析一帧
 * @param   data 累积缓冲区指针
 * @param   len 缓冲区字节长度
 * @param   max_frame 单帧最大字节数
 * @param   out 成功时回填的帧
 * @param   consumed 成功时回填已消耗的字节数
 * @return  Ok 表示解析成功；NeedMore 表示数据不足；Bad 表示数据损坏
 * **********************************************************************
 * @remarks
 * 数据损坏（Bad）时应断开连接
 ************************************************************************/
DecodeStatus decodeFrame( const char* data,
                           std::size_t len,
                           std::size_t max_frame,
                           Frame& out,
                           std::size_t& consumed );

// ---- 载荷构造/解析 ----

/************************************************************************
 * @brief   构造 HELLO 载荷
 * @param   name 节点名称
 * @param   uuid_hex 节点 UUID 十六进制字符串
 * @param   host_id 共享内存域 ID
 * @param   caps 能力位集合
 * @param   endpoint 主通告端点
 * @param   udp_endpoint UDP 单播通告端点，缺省为空
 * @param   ipc_endpoint UDS 通告端点，缺省为空
 * @return  返回构造好的载荷字节字符串
 * **********************************************************************
 * @remarks
 * HELLO/WELCOME 线格式：
 *   name_len u8 | name | uuid16 | host_id(u16+bytes) | caps u32
 *   | endpoint(u16+bytes)
 *   | udp_endpoint(u16+bytes, 可选尾字段, 缺省=空)
 *   | ipc_endpoint(u16+bytes, 可选尾字段, 缺省=空)  // "ipc/<socket 路径>"
 *   | system_id(u16+bytes, 可选尾字段, 缺省=空, DESIGN §18)
 ************************************************************************/
std::string encodeHello( const std::string& name,
                          const std::string& uuid_hex,
                          const std::string& host_id,
                          std::uint32_t caps,
                          const std::string& endpoint,
                          const std::string& udp_endpoint = {},
                          const std::string& ipc_endpoint = {},
                          const std::string& system_id = {} );

/************************************************************************
 * @brief   HELLO 载荷解析结果
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/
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
    std::string system_id;     // 对端逻辑系统 ID（DESIGN §18；空=旧对端，按 host_id 理解）
};

/************************************************************************
 * @brief   解析 HELLO 载荷
 * @param   p 载荷字节字符串
 * @param   out 成功时回填的解析结果
 * @return  true 表示解析成功；false 表示载荷非法
 * **********************************************************************
 * @remarks
 ************************************************************************/
bool decodeHello( const std::string& p, HelloInfo& out );

/************************************************************************
 * @brief   构造 SUB 载荷
 * @param   pattern 订阅主题表达式
 * @param   reliability 可靠性等级
 * @param   transports 期望传输通道位集合
 * @param   priority 优先级
 * @param   deadline_ms 投递时限（毫秒）
 * @return  返回构造好的载荷字节字符串
 * **********************************************************************
 * @remarks
 * SUB 线格式：topic(u16+bytes) | rel u8 | transports u8 | prio u8
 *   | deadline u16 | seq_hint u32
 ************************************************************************/
std::string encodeSub( const std::string& pattern,
                        std::uint8_t reliability,
                        std::uint8_t transports,
                        std::uint8_t priority,
                        std::uint16_t deadline_ms );

/************************************************************************
 * @brief   SUB 载荷解析结果
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/
struct SubInfo
{
    std::string pattern;
    std::uint8_t reliability  = 1;
    std::uint8_t transports   = kTransTcp;
    std::uint8_t priority     = 5;
    std::uint16_t deadline_ms = 0;
};

/************************************************************************
 * @brief   解析 SUB 载荷
 * @param   p 载荷字节字符串
 * @param   out 成功时回填的解析结果
 * @return  true 表示解析成功；false 表示载荷非法
 * **********************************************************************
 * @remarks
 ************************************************************************/
bool decodeSub( const std::string& p, SubInfo& out );

/************************************************************************
 * @brief   构造 UNSUB 载荷
 * @param   pattern 要取消订阅的主题表达式
 * @return  返回构造好的载荷字节字符串
 * **********************************************************************
 * @remarks
 * UNSUB 线格式：topic(u16+bytes)
 ************************************************************************/
std::string encodeUnsub( const std::string& pattern );

/************************************************************************
 * @brief   解析 UNSUB 载荷
 * @param   p 载荷字节字符串
 * @param   pattern 成功时回填的主题表达式
 * @return  true 表示解析成功；false 表示载荷非法
 * **********************************************************************
 * @remarks
 ************************************************************************/
bool decodeUnsub( const std::string& p, std::string& pattern );

/************************************************************************
 * @brief   构造 DATA 载荷
 * @param   src_uuid_hex 发送者 UUID 十六进制字符串
 * @param   data 用户数据指针
 * @param   len 用户数据字节长度
 * @return  返回构造好的载荷字节字符串
 * **********************************************************************
 * @remarks
 * DATA 线格式：src uuid16 | user bytes
 ************************************************************************/
std::string encodeDataPayload( const std::string& src_uuid_hex,
                                 const void* data,
                                 std::size_t len );

/************************************************************************
 * @brief   拆解 DATA 载荷
 * @param   p 载荷字节字符串
 * @param   src_uuid_hex 成功时回填的发送者 UUID 十六进制字符串
 * @param   body 成功时回填的用户数据
 * @return  true 表示拆解成功；false 表示载荷非法
 * **********************************************************************
 * @remarks
 ************************************************************************/
bool splitDataPayload( const std::string& p,
                         std::string& src_uuid_hex,
                         std::string& body );

/************************************************************************
 * @brief   构造 SHM_DATA 载荷
 * @param   src_uuid_hex 发送者 UUID 十六进制字符串
 * @param   desc_bytes 共享内存描述符定长字节指针
 * @param   desc_len 描述符字节长度
 * @return  返回构造好的载荷字节字符串
 * **********************************************************************
 * @remarks
 * SHM_DATA 线格式：src uuid16 | yyshm::Descriptor 定长字节
 * （仅同机传递，同 ABI 直存，DESIGN §7）
 ************************************************************************/
std::string encodeShmPayload( const std::string& src_uuid_hex,
                                const void* desc_bytes,
                                std::size_t desc_len );

/************************************************************************
 * @brief   拆解 SHM_DATA 载荷
 * @param   p 载荷字节字符串
 * @param   src_uuid_hex 成功时回填的发送者 UUID 十六进制字符串
 * @param   desc_bytes 成功时回填的描述符定长字节
 * @return  true 表示拆解成功；false 表示载荷非法
 * **********************************************************************
 * @remarks
 ************************************************************************/
bool splitShmPayload( const std::string& p,
                        std::string& src_uuid_hex,
                        std::string& desc_bytes );

/************************************************************************
 * @brief   构造 RPC_REQ 载荷
 * @param   src_uuid_hex 发送者 UUID 十六进制字符串
 * @param   request 请求字节序列
 * @return  返回构造好的载荷字节字符串
 * **********************************************************************
 * @remarks
 * RPC_REQ 线格式：src uuid16 | request bytes
 * （service 走帧 topic，call id 走帧 corr_id）
 ************************************************************************/
std::string encodeRpcReq( const std::string& src_uuid_hex,
                            const std::string& request );

/************************************************************************
 * @brief   拆解 RPC_REQ 载荷
 * @param   p 载荷字节字符串
 * @param   src_uuid_hex 成功时回填的发送者 UUID 十六进制字符串
 * @param   request 成功时回填的请求字节序列
 * @return  true 表示拆解成功；false 表示载荷非法
 * **********************************************************************
 * @remarks
 ************************************************************************/
bool splitRpcReq( const std::string& p,
                    std::string& src_uuid_hex,
                    std::string& request );

/************************************************************************
 * @brief   构造 RPC_REP 载荷
 * @param   status 应答状态码（数值 == yymw::RpcStatus）
 * @param   reply 应答字节序列
 * @return  返回构造好的载荷字节字符串
 * **********************************************************************
 * @remarks
 * RPC_REP 线格式：status u8 | reply bytes（status 数值 == yymw::RpcStatus，
 * DESIGN §8）
 ************************************************************************/
std::string encodeRpcRep( std::uint8_t status, const std::string& reply );

/************************************************************************
 * @brief   解析 RPC_REP 载荷
 * @param   p 载荷字节字符串
 * @param   status 成功时回填的应答状态码
 * @param   reply 成功时回填的应答字节序列
 * @return  true 表示解析成功；false 表示载荷非法
 * **********************************************************************
 * @remarks
 ************************************************************************/
bool parseRpcRep( const std::string& p,
                    std::uint8_t& status,
                    std::string& reply );

}  // namespace core
}  // namespace yymw
