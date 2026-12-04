#pragma once

#include <cstdint>
#include <string>

#include "yymw/export.h"

namespace yymw {

/************************************************************************
 * @brief RPC 调用结果状态码（DESIGN §8）
 *
 * 线协议按数值序列化（见 core RpcStatus 编码），公开值与内部保持一致。
 ************************************************************************/
enum class RpcStatus : std::uint8_t
{
    Ok = 0,
    Timeout = 1,
    NoService = 2,
    PeerError = 3,
    TransportError = 4,
    Cancelled = 5,
};

/************************************************************************
 * @brief RPC 调用结果：状态 + 返回值 + 错误描述
 *
 * RpcClient 的返回值承载完整错误语义；`ok()` 为真时 `value` 为服务应答。
 ************************************************************************/
struct YYMW_API RpcResult
{
    RpcStatus status = RpcStatus::Ok;
    std::string value;   ///< 服务返回值（status==Ok 时有效）
    std::string error;   ///< 错误描述（status!=Ok 时可读）

    [[nodiscard]] bool ok() const { return status == RpcStatus::Ok; }

    RpcResult() = default;
    RpcResult(RpcStatus s, std::string v, std::string e)
        : status(s)
        , value(std::move(v))
        , error(std::move(e))
    {
    }
};

}  // namespace yymw
