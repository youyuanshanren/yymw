/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   全局错误码：数值 ID 稳定，按模块分段，可用于日志、跨进程传递和 API
 * 返回
 * @file    error_code.h
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

#pragma once

#include <cstdint>
#include <ostream>
#include <string>

#include "yymw/export.h"

namespace yyshm {
enum class FdStatus : std::uint32_t;
}  // namespace yyshm

namespace yymw {

enum class RpcStatus : std::uint8_t;

/************************************************************************
 * @brief   全局错误码：数值 ID 稳定，按模块分段，可用于日志、跨进程传递和 API
 * 返回
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 * 分段约定（一旦发布不再变更数值）：
 *   0        成功
 *   1000~1999 通用
 *   2000~2999 配置
 *   3000~3999 传输
 *   4000~4999 发现
 *   5000~5999 共享内存
 *   6000~6999 RPC
 *   7000~7999 ACL
 *   8000~8999 分块/重组
 *   9000~9999 中间件/生命周期
 *   9999     未知（未登记的错误码也按 Unknown 处理）
 ************************************************************************/
enum class ErrorCode : std::uint32_t
{
    Ok = 0,

    // ---- 通用 1000 ----
    InvalidArgument    = 1001,
    InvalidState       = 1002,
    NotInitialized     = 1003,
    AlreadyInitialized = 1004,
    NotFound           = 1005,
    AlreadyExists      = 1006,
    PermissionDenied   = 1007,
    Timeout            = 1008,
    WouldBlock         = 1009,
    OutOfMemory        = 1010,
    BufferTooSmall     = 1011,
    MessageTooLarge    = 1012,
    OperationCancelled = 1013,
    Unsupported        = 1014,
    InternalError      = 1015,

    // ---- 配置 2000 ----
    ConfigParseError   = 2001,
    ConfigFileNotFound = 2002,
    ConfigInvalidValue = 2003,
    ConfigUnknownField = 2004,

    // ---- 传输 3000 ----
    TransportError          = 3001,
    TransportConnectFailed  = 3002,
    TransportDisconnected   = 3003,
    TransportSendFailed     = 3004,
    TransportRecvFailed     = 3005,
    TransportAddressInvalid = 3006,
    TransportNoRoute        = 3007,
    TransportFrameInvalid   = 3008,
    /// 本机网络链路断开（网线拔出/网卡 down，链路监控发现）
    TransportLinkDown       = 3009,
    /// 对端心跳超时（keepalive_ms/peer_timeout_ms 判死）
    TransportHeartbeatTimeout = 3010,

    // ---- 发现 4000 ----
    DiscoveryError        = 4001,
    DiscoveryPeerNotFound = 4002,
    DiscoveryLeaseExpired = 4003,
    DiscoveryNoMatch      = 4004,

    // ---- 共享内存 5000 ----
    ShmError           = 5001,
    ShmAllocFailed     = 5002,
    ShmAttachFailed    = 5003,
    ShmMapFailed       = 5004,
    ShmRefcountCorrupt = 5005,
    ShmSegmentFull     = 5006,
    ShmFdPassDenied    = 5007,
    ShmFdNotFound      = 5008,

    // ---- RPC 6000 ----
    RpcError     = 6001,
    RpcTimeout   = 6002,
    RpcNoService = 6003,
    RpcPeerError = 6004,
    RpcCancelled = 6005,

    // ---- ACL 7000 ----
    AclError  = 7001,
    AclDenied = 7002,

    // ---- 分块/重组 8000 ----
    ChunkError             = 8001,
    ChunkReassembleTimeout = 8002,
    ChunkInvalidFrame      = 8003,

    // ---- 中间件 9000 ----
    MiddlewareError          = 9001,
    MiddlewareShutdownFailed = 9002,
    TopicNotFound            = 9003,

    Unknown = 9999,
};

/************************************************************************
 * @brief   返回错误码的短名（符号名）
 * @param   code 错误码
 * @return  错误码的符号名，未登记时返回“Unknown”
 * **********************************************************************
 * @remarks
 ************************************************************************/
YYMW_API const char* error_name( ErrorCode code ) noexcept;

/************************************************************************
 * @brief   返回错误码的文字描述
 * @param   code 错误码
 * @return  错误码的文字描述，未登记时返回“未知错误”
 * **********************************************************************
 * @remarks
 ************************************************************************/
YYMW_API const char* error_message( ErrorCode code ) noexcept;

/************************************************************************
 * @brief   判断错误码是否为已登记的错误码
 * @param   code 错误码
 * @return  true 表示为已登记错误码（Ok 计入，Unknown 与未登记值不计入）；false
 *           表示未登记
 * **********************************************************************
 * @remarks
 ************************************************************************/
YYMW_API bool is_known_error( ErrorCode code ) noexcept;

/************************************************************************
 * @brief   将错误码格式化为可打印的错误描述
 * @param   code 错误码
 * @param   detail 附加的细节描述，为空时不输出
 * @return  形如“[1008 Timeout] 操作超时[: detail]”的格式化字符串
 * **********************************************************************
 * @remarks
 ************************************************************************/
YYMW_API std::string format_error( ErrorCode code,
                                   const std::string& detail = {} );

/************************************************************************
 * @brief   错误信息载体：全局错误码 + 上下文细节，可返回或保存后统一打印
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/
struct YYMW_API ErrorInfo
{
    ErrorCode code = ErrorCode::Ok;
    std::string detail;

    /************************************************************************
     * @brief   判断错误信息是否表示成功
     * @return  true 表示错误码为 Ok；false 表示失败
     * **********************************************************************
     * @remarks
     ************************************************************************/
    [[nodiscard]] bool ok() const noexcept { return code == ErrorCode::Ok; }

    /************************************************************************
     * @brief   返回统一格式化的错误描述
     * @return  由 code 与 detail 格式化得到的错误描述字符串
     * **********************************************************************
     * @remarks
     ************************************************************************/
    [[nodiscard]] std::string message() const
    {
        return format_error( code, detail );
    }
};

/************************************************************************
 * @brief   将 RPC 状态码桥接为全局错误码
 * @param   status RPC 状态码
 * @return  对应的全局错误码
 * **********************************************************************
 * @remarks
 ************************************************************************/
YYMW_API ErrorCode to_error_code( RpcStatus status ) noexcept;

/************************************************************************
 * @brief   将 fd 状态码桥接为全局错误码
 * @param   status yyshm 的 fd 状态码
 * @return  对应的全局错误码
 * **********************************************************************
 * @remarks
 ************************************************************************/
YYMW_API ErrorCode to_error_code( yyshm::FdStatus status ) noexcept;

/************************************************************************
 * @brief   支持 std::cout / 日志流直接打印 ErrorCode（ADL 自动找到）
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/
inline std::ostream& operator<<( std::ostream& os, ErrorCode code )
{
    return os
           << '[' << static_cast<std::uint32_t>( code ) << ' '
           << error_name( code )
           << "] "

           /************************************************************************
            * @brief   向输出流追加错误码的文字描述
            * **********************************************************************
            * @remarks
            * 该行是 ErrorCode 流输出运算符 operator<< 实现的一部分
            ************************************************************************/
           << error_message( code );
}

}  // namespace yymw
