#pragma once

#include <memory>
#include <string>

#include "yymw/export.h"

namespace yymw {

class IRpcServerBackend;
class Middleware;

/// RPC 服务端（保留 libmw 语义，SHM 不作用于 RPC 控制面）
class YYMW_API RpcServer
{
public:
    ~RpcServer();

    RpcServer( const RpcServer& )            = delete;
    RpcServer& operator=( const RpcServer& ) = delete;
    RpcServer( RpcServer&& ) noexcept;
    RpcServer& operator=( RpcServer&& ) noexcept;

    void shutdown();
    [[nodiscard]] bool is_initialized() const;

private:
    friend class Middleware;
    explicit RpcServer( std::unique_ptr<IRpcServerBackend> backend );
    std::unique_ptr<IRpcServerBackend> impl_;
};

}  // namespace yymw
