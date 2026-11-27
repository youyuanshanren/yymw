#include <zenoh.hxx>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <string>

#include "zenoh_backend.h"

namespace yymw {

/************************************************************************
 * @brief Zenoh RPC 客户端
 *
 * 使用 session->get() 发起查询，回调中取第一条 OK reply。
 *
 * 关键点：回调可能在本函数返回之后才被调用（超时/后台完成），
 * 因此共享状态必须用 shared_ptr 捕获，不能捕获栈变量 —— 这是
 * libmw 版本的一个隐患，这里做了修正。
 ************************************************************************/
struct ZenohRpcClientBackend::Impl
{
    ZenohBackend*                   backend = nullptr;
    std::unique_ptr<zenoh::KeyExpr> key_expr;
    bool                            initialized = false;
};

namespace {

/// 同步调用的共享状态，由 zenoh 回调与调用线程共同持有
struct SyncCallState
{
    std::mutex              mutex;
    std::condition_variable cv;
    std::string             reply;
    bool                    done = false;

    void finish( std::string value )
    {
        {
            std::lock_guard<std::mutex> lk( mutex );
            if ( done )
            {
                return;
            }
            reply = std::move( value );
            done  = true;
        }
        cv.notify_all();
    }
};

/// 异步调用的共享状态：确保回调只触发一次
struct AsyncCallState
{
    std::function<void( const std::string& )> callback;
    std::atomic<bool>                         fired{ false };

    void finish( std::string value )
    {
        if ( fired.exchange( true, std::memory_order_acq_rel ) )
        {
            return;
        }
        try
        {
            callback( value );
        }
        catch ( ... )
        {
        }
    }
};

}  // namespace

ZenohRpcClientBackend::ZenohRpcClientBackend()
    : pimpl_( std::make_unique<Impl>() )
{
}

ZenohRpcClientBackend::~ZenohRpcClientBackend() = default;

bool ZenohRpcClientBackend::initialize( ZenohBackend* backend,
                                        const std::string& service )
{
    if ( backend == nullptr || backend->session() == nullptr )
    {
        return false;
    }

    try
    {
        pimpl_->backend  = backend;
        pimpl_->key_expr = std::make_unique<zenoh::KeyExpr>( service );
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

std::string ZenohRpcClientBackend::call( const std::string& request,
                                         std::uint64_t      timeout_ms )
{
    if ( !pimpl_->initialized || pimpl_->backend == nullptr
         || pimpl_->backend->session() == nullptr )
    {
        return {};
    }

    auto state = std::make_shared<SyncCallState>();

    try
    {
        zenoh::Session::GetOptions opts;
        opts.payload    = zenoh::Bytes( request );
        opts.timeout_ms = timeout_ms;

        pimpl_->backend->session()->get(
            *pimpl_->key_expr,
            "",
            [ state ]( zenoh::Reply& reply )
            {
                if ( reply.is_ok() )
                {
                    state->finish( reply.get_ok().get_payload().as_string() );
                }
                else
                {
                    // 错误回复：按空结果结束，避免调用方一直等
                    state->finish( {} );
                }
            },
            [ state ]() { state->finish( {} ); },
            std::move( opts ) );
    }
    catch ( const zenoh::ZException& )
    {
        return {};
    }
    catch ( ... )
    {
        return {};
    }

    std::unique_lock<std::mutex> lk( state->mutex );
    if ( !state->cv.wait_for( lk,
                              std::chrono::milliseconds( timeout_ms ),
                              [ &state ] { return state->done; } ) )
    {
        return {};
    }
    return state->reply;
}

void ZenohRpcClientBackend::call_async(
    const std::string& request,
    std::function<void( const std::string& )> reply_callback,
    std::uint64_t timeout_ms )
{
    if ( !pimpl_->initialized || pimpl_->backend == nullptr
         || pimpl_->backend->session() == nullptr || !reply_callback )
    {
        return;
    }

    auto state = std::make_shared<AsyncCallState>();
    state->callback = std::move( reply_callback );

    try
    {
        zenoh::Session::GetOptions opts;
        opts.payload    = zenoh::Bytes( request );
        opts.timeout_ms = timeout_ms;

        pimpl_->backend->session()->get(
            *pimpl_->key_expr,
            "",
            [ state ]( zenoh::Reply& reply )
            {
                if ( reply.is_ok() )
                {
                    state->finish( reply.get_ok().get_payload().as_string() );
                }
                else
                {
                    state->finish( {} );
                }
            },
            [ state ]() { state->finish( {} ); },
            std::move( opts ) );
    }
    catch ( const zenoh::ZException& )
    {
        state->finish( {} );
    }
    catch ( ... )
    {
        state->finish( {} );
    }
}

void ZenohRpcClientBackend::shutdown()
{
    pimpl_->key_expr.reset();

    if ( pimpl_->backend != nullptr )
    {
        pimpl_->backend->release();
        pimpl_->backend = nullptr;
    }
    pimpl_->initialized = false;
}

}  // namespace yymw
