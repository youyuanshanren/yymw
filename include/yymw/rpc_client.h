/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   / RPC 客户端
 * @file    rpc_client.h
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include "yymw/export.h"
#include "yymw/rpc_result.h"

namespace yymw {

class IRpcClientBackend;
class Middleware;

/// RPC 客户端
class YYMW_API RpcClient
{
public:
    ~RpcClient();

    RpcClient(const RpcClient&) = delete;
    RpcClient& operator=(const RpcClient&) = delete;
    RpcClient(RpcClient&&) noexcept;
    RpcClient& operator=(RpcClient&&) noexcept;

    std::string call(const std::string& request, std::uint64_t timeout_ms = 10000);

    /// 携带错误码的同步调用（DESIGN §8）。返回是否为成功应答；详细状态写入 out。
    bool call(const std::string& request, RpcResult& out, std::uint64_t timeout_ms = 10000);

    void call_async(const std::string& request, std::function<void(const std::string&)> reply,
                    std::uint64_t timeout_ms = 10000);

    /// 携带错误码的异步调用（DESIGN §8）。
    void call_async(const std::string& request, std::function<void(const RpcResult&)> reply,
                    std::uint64_t timeout_ms = 10000);

    void shutdown();
    [[nodiscard]] bool is_initialized() const;

private:
    friend class Middleware;
    explicit RpcClient(std::unique_ptr<IRpcClientBackend> backend);
    std::unique_ptr<IRpcClientBackend> impl_;
};

}  // namespace yymw
