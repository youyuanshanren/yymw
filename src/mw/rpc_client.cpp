#include "yymw/rpc_client.h"

#include <utility>

#include "../backend_base.h"

namespace yymw {

RpcClient::RpcClient( std::unique_ptr<IRpcClientBackend> backend )
    : impl_( std::move( backend ) )
{
}

RpcClient::~RpcClient() = default;

RpcClient::RpcClient( RpcClient&& ) noexcept            = default;
RpcClient& RpcClient::operator=( RpcClient&& ) noexcept = default;

std::string RpcClient::call( const std::string& request,
                             std::uint64_t timeout_ms )
{
    if ( !impl_ )
    {
        return {};
    }
    return impl_->call( request, timeout_ms );
}

void RpcClient::call_async( const std::string& request,
                            std::function<void( const std::string& )> reply,
                            std::uint64_t timeout_ms )
{
    if ( impl_ )
    {
        impl_->call_async( request, std::move( reply ), timeout_ms );
    }
}

void RpcClient::shutdown()
{
    if ( impl_ )
    {
        impl_->shutdown();
        impl_.reset();
    }
}

bool RpcClient::is_initialized() const
{
    return impl_ != nullptr;
}

}  // namespace yymw
