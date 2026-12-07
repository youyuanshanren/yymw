/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   yymw 实现：rpc_client.cpp
 * @file    rpc_client.cpp
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

#include "yymw/rpc_client.h"

#include <utility>

#include "yymw/backend.h"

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

bool RpcClient::call( const std::string& request,
                      RpcResult& out,
                      std::uint64_t timeout_ms )
{
    if ( !impl_ )
    {
        out = RpcResult { RpcStatus::TransportError,
                          std::string(),
                          "rpc client not initialized" };
        return false;
    }
    out = impl_->call_result( request, timeout_ms );
    return out.ok();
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

void RpcClient::call_async( const std::string& request,
                            std::function<void( const RpcResult& )> reply,
                            std::uint64_t timeout_ms )
{
    if ( impl_ )
    {
        impl_->call_async_result( request, std::move( reply ), timeout_ms );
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
