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

#include <chrono>
#include <thread>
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
    out = impl_->callResult( request, timeout_ms );
    return out.ok();
}

bool RpcClient::waitForService( std::uint64_t timeout_ms )
{
    if ( !impl_ )
    {
        return false;
    }
    const auto deadline = std::chrono::steady_clock::now()
                          + std::chrono::milliseconds( timeout_ms );
    for ( ;; )
    {
        if ( impl_->hasService() )
        {
            return true;
        }
        if ( std::chrono::steady_clock::now() >= deadline )
        {
            return false;
        }
        std::this_thread::sleep_for( std::chrono::milliseconds( 20 ) );
    }
}

void RpcClient::callAsync( const std::string& request,
                            std::function<void( const std::string& )> reply,
                            std::uint64_t timeout_ms )
{
    if ( impl_ )
    {
        impl_->callAsync( request, std::move( reply ), timeout_ms );
    }
}

void RpcClient::callAsync( const std::string& request,
                            std::function<void( const RpcResult& )> reply,
                            std::uint64_t timeout_ms )
{
    if ( impl_ )
    {
        impl_->callAsyncResult( request, std::move( reply ), timeout_ms );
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

bool RpcClient::isInitialized() const
{
    return impl_ != nullptr;
}

}  // namespace yymw
