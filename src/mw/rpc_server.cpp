#include "yymw/rpc_server.h"

#include "yymw/backend.h"

namespace yymw {

RpcServer::RpcServer(std::unique_ptr<IRpcServerBackend> backend)
    : impl_(std::move(backend))
{
}

RpcServer::~RpcServer() = default;

RpcServer::RpcServer(RpcServer&&) noexcept = default;
RpcServer& RpcServer::operator=(RpcServer&&) noexcept = default;

void RpcServer::shutdown()
{
    if (impl_) {
        impl_->shutdown();
        impl_.reset();
    }
}

bool RpcServer::is_initialized() const
{
    return impl_ != nullptr;
}

}  // namespace yymw
