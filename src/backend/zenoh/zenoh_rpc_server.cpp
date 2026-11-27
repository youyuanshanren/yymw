#include <zenoh.hxx>

#include <memory>
#include <string>

#include "zenoh_backend.h"

namespace yymw {

/************************************************************************
 * @brief Zenoh RPC 服务端
 *
 * 用 Queryable 实现请求/回复：
 *   - 收到 Query 后读取 payload 作为请求；
 *   - 调用用户 handler；
 *   - 用同一 key expression 回复结果。
 *
 * 使用 session 级 API（declare_queryable）而非 Querier，兼容
 * zenoh-pico（pico 无 querier，queryable 为本地语义）。
 ************************************************************************/
struct ZenohRpcServerBackend::Impl
{
    ZenohBackend*                          backend = nullptr;
    std::unique_ptr<zenoh::KeyExpr>        key_expr;
    std::unique_ptr<zenoh::Queryable<void>> queryable;
    bool                                   initialized = false;
};

ZenohRpcServerBackend::ZenohRpcServerBackend()
    : pimpl_( std::make_unique<Impl>() )
{
}

ZenohRpcServerBackend::~ZenohRpcServerBackend() = default;

bool ZenohRpcServerBackend::initialize(
    ZenohBackend* backend,
    const std::string& service,
    std::function<std::string( const std::string& )> handler )
{
    if ( backend == nullptr || backend->session() == nullptr || !handler )
    {
        return false;
    }

    try
    {
        pimpl_->backend  = backend;
        pimpl_->key_expr = std::make_unique<zenoh::KeyExpr>( service );

        pimpl_->queryable = std::make_unique<zenoh::Queryable<void>>(
            backend->session()->declare_queryable(
                *pimpl_->key_expr,
                // on_query：处理一次 RPC 请求
                [ h = std::move( handler ) ]( zenoh::Query& query ) mutable
                {
                    std::string request;
                    if ( auto payload = query.get_payload();
                         payload.has_value() )
                    {
                        request = payload->get().as_string();
                    }

                    std::string reply;
                    try
                    {
                        reply = h( request );
                    }
                    catch ( ... )
                    {
                        // 业务异常不能让回调穿透 zenoh 线程
                        reply.clear();
                    }

                    try
                    {
                        query.reply( query.get_keyexpr(),
                                     zenoh::Bytes( std::move( reply ) ) );
                    }
                    catch ( ... )
                    {
                    }
                },
                // on_drop
                [] {} ) );

        backend->acquire();
        pimpl_->initialized = true;
        return true;
    }
    catch ( const zenoh::ZException& )
    {
        return false;
    }
    catch ( ... )
    {
        return false;
    }
}

void ZenohRpcServerBackend::shutdown()
{
    if ( pimpl_->queryable )
    {
        try
        {
            std::move( *pimpl_->queryable ).undeclare();
        }
        catch ( ... )
        {
        }
    }
    pimpl_->queryable.reset();
    pimpl_->key_expr.reset();

    if ( pimpl_->backend != nullptr )
    {
        pimpl_->backend->release();
        pimpl_->backend = nullptr;
    }
    pimpl_->initialized = false;
}

}  // namespace yymw
