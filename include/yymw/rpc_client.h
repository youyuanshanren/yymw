#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include "yymw/export.h"

namespace yymw {

class IRpcClientBackend;
class Middleware;

/// RPC 客户端
class YYMW_API RpcClient
{
public:
    ~RpcClient();

    RpcClient( const RpcClient& )            = delete;
    RpcClient& operator=( const RpcClient& ) = delete;
    RpcClient( RpcClient&& ) noexcept;
    RpcClient& operator=( RpcClient&& ) noexcept;

    std::string call( const std::string& request,
                      std::uint64_t timeout_ms = 10000 );

    void call_async( const std::string& request,
                     std::function<void( const std::string& )> reply,
                     std::uint64_t timeout_ms = 10000 );

    void shutdown();
    [[nodiscard]] bool is_initialized() const;

private:
    friend class Middleware;
    explicit RpcClient( std::unique_ptr<IRpcClientBackend> backend );
    std::unique_ptr<IRpcClientBackend> impl_;
};

}  // namespace yymw
